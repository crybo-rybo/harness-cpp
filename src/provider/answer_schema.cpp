#include "provider/answer_schema.hpp"

#include "kernel/error.hpp"
#include "kernel/json_text.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

// Leave room for the Anthropic request envelope (body -> output_config -> format ->
// schema).
constexpr std::size_t max_reduced_schema_depth = schemacpp::max_json_depth - 4;

// A schema node is a JsonView at the root and behind a `$ref`, and a JsonRef below.
// The two share their members, so the functions that walk a schema take either.
template <typename Node>
[[nodiscard]] bool has_type(const Node& schema, const std::string_view name) {
  const auto type = schema.find("type");
  return type && (type->string() == name ||
                  std::ranges::any_of(type->elements(), [name](const auto& element) {
                    return element.string() == name;
                  }));
}

// An object's members in the order of its text. JsonView sorts them by name, but every
// value still points at its place in the one text they were all parsed from.
template <typename Node> [[nodiscard]] auto members_as_written(const Node& object) {
  std::vector<std::pair<std::string_view, schemacpp::JsonRef>> members;
  for (const auto [name, value] : object.members()) {
    members.emplace_back(name, value);
  }
  std::ranges::sort(members, std::ranges::less{},
                    [](const auto& member) { return member.second.source().data(); });
  return members;
}

// Unescapes one RFC 6901 JSON Pointer reference token (~1 -> /, ~0 -> ~).
// Returns nullopt if the token contains a malformed '~' escape.
[[nodiscard]] std::optional<std::string>
unescape_pointer_token(const std::string_view token) {
  std::string decoded;
  decoded.reserve(token.size());
  for (std::size_t index = 0; index < token.size(); ++index) {
    if (token[index] != '~') {
      decoded.push_back(token[index]);
      continue;
    }
    if (index + 1 >= token.size() ||
        (token[index + 1] != '0' && token[index + 1] != '1')) {
      return std::nullopt;
    }
    decoded.push_back(token[index + 1] == '1' ? '/' : '~');
    ++index;
  }
  return decoded;
}

struct ObjectText {
  std::string members{};

  void add(const std::string_view key, const std::string_view value) {
    members.append(members.empty() ? "" : ",")
        .append(schemacpp::escape_json_string(key))
        .append(":")
        .append(value);
  }

  [[nodiscard]] std::string text() const { return "{" + members + "}"; }
};

// How a constraint reads in a description. The value goes between the two texts, and
// is left out where `after` is empty.
struct Phrase {
  std::string_view keyword{};
  std::string_view before{};
  std::string_view after{};
};

constexpr std::array phrases{
    Phrase{"contentEncoding", "The encoding is ", "."},
    Phrase{"default", "The default is ", "."},
    Phrase{"deprecated", "Deprecated.", ""},
    Phrase{"exclusiveMaximum", "Must be less than ", "."},
    Phrase{"exclusiveMinimum", "Must be greater than ", "."},
    Phrase{"format", "The format is ", "."},
    Phrase{"maxItems", "The number of items must be at most ", "."},
    Phrase{"maxLength", "The number of characters must be at most ", "."},
    Phrase{"maximum", "Must be at most ", "."},
    Phrase{"minItems", "The number of items must be at least ", "."},
    Phrase{"minLength", "The number of characters must be at least ", "."},
    Phrase{"minimum", "Must be at least ", "."},
    Phrase{"multipleOf", "Must be a multiple of ", "."},
    Phrase{"pattern", "Must match the regular expression ", "."},
    Phrase{"uniqueItems", "No two items may be equal.", ""},
};

// One sentence for a keyword the API refuses, after a space. `false` turns a keyword
// off, except as a default value.
[[nodiscard]] std::string sentence(const std::string_view keyword,
                                   const schemacpp::JsonRef& value) {
  if (value.boolean() == false && keyword != "default") {
    return {};
  }
  const auto json = value.to_json().text;
  const auto* const phrase = std::ranges::find(phrases, keyword, &Phrase::keyword);
  if (phrase == phrases.end()) {
    return std::format(" The schema also says {}: {}.",
                       schemacpp::escape_json_string(keyword), json);
  }
  return phrase->after.empty()
             ? std::format(" {}", phrase->before)
             : std::format(" {}{}{}", phrase->before, json, phrase->after);
}

// Follows "Schema rules" of Claude's structured outputs documentation, for every model
// alike.
class ClaudeSchema final {
public:
  explicit ClaudeSchema(const schemacpp::JsonView& root) : root_(root) {}

  [[nodiscard]] Result<schemacpp::Json> reduce() {
    if (!schema_describes_object(root_)) {
      return refuse("$", "must describe a JSON object");
    }
    auto reduced = node(root_, "$", 1);
    if (!reduced) {
      return std::unexpected(std::move(reduced.error()));
    }
    for (const std::string group : {"$defs", "definitions"}) {
      const auto prefix = "#/" + group + "/";
      ObjectText definitions;
      for (const auto& [reference, definition] : definitions_) {
        if (reference.starts_with(prefix)) {
          const auto decoded = unescape_pointer_token(reference.substr(prefix.size()));
          if (!decoded) {
            return refuse("$", "has an invalid $ref JSON Pointer escape");
          }
          definitions.add(*decoded, definition);
        }
      }
      if (!definitions.members.empty()) {
        reduced->add(group, definitions.text());
      }
    }
    auto text = reduced->text();
    const auto parsed = schemacpp::JsonView::parse(text);
    if (!parsed || parsed->depth() > max_reduced_schema_depth) {
      return refuse("$", "nests arrays and objects too deeply");
    }
    return schemacpp::Json{.text = std::move(text)};
  }

private:
  [[nodiscard]] static std::unexpected<Error> refuse(const std::string& path,
                                                     const std::string_view problem) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_argument,
                   std::format("response format schema at {} {}", path, problem)));
  }

  // Whether the API takes the keyword as it stands.
  [[nodiscard]] static bool accepted(const std::string_view keyword,
                                     const schemacpp::JsonRef& value) {
    constexpr auto formats = std::to_array<std::string_view>(
        {"date", "date-time", "duration", "email", "hostname", "ipv4", "ipv6", "time",
         "uri", "uuid"});
    if (keyword == "enum") {
      return std::ranges::none_of(value.elements(), [](const auto& element) {
        return element.is_array() || element.is_object();
      });
    }
    if (keyword == "format") {
      return std::ranges::contains(formats, value.string().value_or(""));
    }
    if (keyword == "minItems") {
      return value.integer() == 0 || value.integer() == 1;
    }
    return keyword == "title" || keyword == "type" || keyword == "const" ||
           keyword == "required";
  }

  template <typename Node>
  [[nodiscard]] Result<ObjectText> node(const Node& schema, const std::string& path,
                                        const std::size_t depth) {
    if (depth > max_reduced_schema_depth) {
      return refuse(path, "nests arrays and objects too deeply");
    }
    const auto reference = schema.find("$ref");
    if (reference) {
      constexpr auto conflicting = std::to_array<std::string_view>({
          "additionalProperties",
          "anyOf",
          "const",
          "enum",
          "items",
          "oneOf",
          "prefixItems",
          "properties",
          "required",
          "type",
      });
      for (const auto [keyword, value] : schema.members()) {
        if (std::ranges::contains(conflicting, keyword)) {
          return refuse(path, "combines $ref with conflicting schema keywords");
        }
      }
    }
    const std::string_view choice = schema.find("anyOf") ? "anyOf" : "oneOf";
    const auto choices = schema.find(choice);
    const auto tuple = schema.find("prefixItems");
    // Keywords that say nothing about a value, and those built below.
    const auto handled = [&](const std::string_view keyword) {
      if (keyword == "$schema" || keyword == "$id" || keyword == "$comment" ||
          keyword == "$defs" || keyword == "definitions" || keyword == "description" ||
          keyword == choice) {
        return true;
      }
      if (choices) {
        // The API takes no `type` beside `anyOf`, and each choice has its own.
        return keyword == "type";
      }
      return keyword == "$ref" || keyword == "properties" ||
             keyword == "additionalProperties" || (keyword == "items" && !tuple);
    };

    ObjectText reduced;
    std::string sentences;
    bool typed = choices || reference;
    for (const auto [keyword, value] : schema.members()) {
      if (handled(keyword)) {
        continue;
      }
      if (accepted(keyword, value) &&
          ((!choices && !reference) || keyword == "title")) {
        reduced.add(keyword, value.to_json().text);
        typed = typed || keyword == "type" || keyword == "enum" || keyword == "const";
      } else {
        sentences.append(sentence(keyword, value));
      }
    }
    auto built = reference ? add_reference(reduced, *reference, path)
                 : choices ? add_choices(reduced, "anyOf", *choices, path, depth)
                           : add_children(reduced, schema, path, depth);
    if (!built) {
      return std::unexpected(std::move(built.error()));
    }
    if (!typed) {
      return refuse(path, "has no type, and Claude's structured outputs cannot express "
                          "a value of any type; give it one");
    }
    add_description(reduced, schema, std::move(sentences));
    return reduced;
  }

  template <typename Node>
  [[nodiscard]] Status add_choices(ObjectText& reduced, const std::string_view key,
                                   const Node& choices, const std::string& path,
                                   const std::size_t depth,
                                   const std::optional<Node>& trailing = std::nullopt) {
    if (!choices.is_array() || choices.empty()) {
      return refuse(path, "must list at least one schema in an array");
    }
    std::string list;
    for (const auto choice : choices.elements()) {
      auto value = node(choice, path, depth + 2);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      list.append(list.empty() ? "[" : ",").append(value->text());
    }
    if (trailing) {
      auto value = node(*trailing, path, depth + 2);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      list.append(",").append(value->text());
    }
    reduced.add(key, list.append("]"));
    return {};
  }

  // Reduces a definition when a reference first reaches it, so that every path is one
  // in the answer. A definition reached again before it is done holds itself.
  template <typename Node>
  [[nodiscard]] Status add_reference(ObjectText& reduced, const Node& reference,
                                     const std::string& path) {
    const std::string target{reference.string().value_or("")};
    if (target == "#") {
      return refuse(path, "contains itself, and Claude's structured outputs do not "
                          "accept a recursive schema; use a flat array whose items "
                          "name their parent");
    }
    const auto name = target.rfind('/');
    const auto group =
        name == std::string::npos ? std::string{} : target.substr(0, name);
    if (group != "#/$defs" && group != "#/definitions") {
      return refuse(path, "has a $ref to something other than one of its definitions");
    }
    const auto token = std::string_view{target}.substr(name + 1);
    if (token.empty()) {
      return refuse(path, "has a $ref with an empty definition name");
    }
    if (!unescape_pointer_token(token)) {
      return refuse(path, "has an invalid $ref JSON Pointer escape");
    }
    const auto [definition, added] = definitions_.try_emplace(target);
    if (!added && definition->second.empty()) {
      return refuse(path, "contains itself, and Claude's structured outputs do not "
                          "accept a recursive schema; use a flat array whose items "
                          "name their parent");
    }
    if (added) {
      const auto schema = root_.at_pointer(target.substr(1));
      if (!schema) {
        return refuse(path, "has a $ref to a definition that does not exist");
      }
      // Definitions sit at root -> $defs -> <name>, three containers deep.
      auto value = node(*schema, path, 3);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      definition->second = value->text();
    }
    reduced.add("$ref", schemacpp::escape_json_string(target));
    return {};
  }

  template <typename Node>
  [[nodiscard]] Status add_children(ObjectText& reduced, const Node& schema,
                                    const std::string& path, const std::size_t depth) {
    if (has_type(schema, "object") || schema.find("properties")) {
      if (auto added = add_properties(reduced, schema, path, depth); !added) {
        return added;
      }
    }
    if (has_type(schema, "array")) {
      return add_items(reduced, schema, path, depth);
    }
    return {};
  }

  // Preserves author-declared property order, such as a reason before the verdict it
  // leads to.
  template <typename Node>
  [[nodiscard]] Status add_properties(ObjectText& reduced, const Node& schema,
                                      const std::string& path,
                                      const std::size_t depth) {
    const auto properties = schema.find("properties");
    if (properties && !properties->is_object()) {
      return refuse(path, "has a properties value that is not an object");
    }
    const auto additional = schema.find("additionalProperties");
    if (additional ? additional->boolean() != false
                   : !properties || properties->empty()) {
      return refuse(path, "allows any key, which Claude's structured outputs cannot "
                          "express; name the keys, or use an array of objects that "
                          "each hold a key and a value");
    }
    if (!properties) {
      reduced.add("properties", "{}");
      reduced.add("additionalProperties", "false");
      return {};
    }
    ObjectText members;
    for (const auto& [name, property] : members_as_written(*properties)) {
      auto value = node(property, std::format("{}.{}", path, name), depth + 2);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      members.add(name, value->text());
    }
    reduced.add("properties", members.text());
    reduced.add("additionalProperties", "false");
    return {};
  }

  // The API has one schema for all items, so an item of a tuple may take the schema of
  // any position (plus any non-false trailing `items` schema). The description sentence
  // for `prefixItems` tells the model which goes where.
  template <typename Node>
  [[nodiscard]] Status add_items(ObjectText& reduced, const Node& schema,
                                 const std::string& path, const std::size_t depth) {
    const auto item = path + "[*]";
    if (const auto positions = schema.find("prefixItems")) {
      const auto extra_items = schema.find("items");
      const auto trailing =
          extra_items && extra_items->boolean() != false ? extra_items : std::nullopt;
      ObjectText items;
      if (auto added =
              add_choices(items, "anyOf", *positions, item, depth + 1, trailing);
          !added) {
        return added;
      }
      reduced.add("items", items.text());
      return {};
    }
    const auto items = schema.find("items");
    if (!items) {
      return refuse(item, "has no schema, and Claude's structured outputs cannot "
                          "express a value of any type; give it one");
    }
    auto value = node(*items, item, depth + 1);
    if (!value) {
      return std::unexpected(std::move(value.error()));
    }
    reduced.add("items", value->text());
    return {};
  }

  template <typename Node>
  static void add_description(ObjectText& reduced, const Node& schema,
                              std::string sentences) {
    const auto original = schema.find("description");
    std::string description{original ? original->string().value_or("") : ""};
    if (description.empty() && !sentences.empty()) {
      sentences.erase(0, 1);
    } else if (!sentences.empty() &&
               !std::string_view{".!?"}.contains(description.back())) {
      description.push_back('.');
    }
    description.append(sentences);
    if (!description.empty()) {
      reduced.add("description", schemacpp::escape_json_string(description));
    }
  }

  const schemacpp::JsonView& root_;
  // Each referenced definition's reduced text by its `$ref`, empty until it is done.
  std::map<std::string, std::string> definitions_{};
};

} // namespace

Result<schemacpp::Json> claude_answer_schema(const schemacpp::Json& schema) {
  return parse_json_object(schema.text, ErrorCategory::invalid_argument,
                           "response format schema must be a valid JSON object")
      .and_then(
          [](const schemacpp::JsonView& view) { return ClaudeSchema{view}.reduce(); });
}

} // namespace harnesscpp::detail
