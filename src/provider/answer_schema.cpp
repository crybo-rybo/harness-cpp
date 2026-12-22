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

template <typename Node>
[[nodiscard]] bool requires_member(const Node& schema, const std::string_view name) {
  const auto required = schema.find("required");
  return required &&
         std::ranges::any_of(required->elements(), [name](const auto& element) {
           return element.string() == name;
         });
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
    auto reduced = node(root_, "$");
    if (!reduced) {
      return std::unexpected(std::move(reduced.error()));
    }
    for (const std::string group : {"$defs", "definitions"}) {
      const auto prefix = "#/" + group + "/";
      ObjectText definitions;
      for (const auto& [reference, definition] : definitions_) {
        if (reference.starts_with(prefix)) {
          definitions.add(reference.substr(prefix.size()), definition);
        }
      }
      if (!definitions.members.empty()) {
        reduced->add(group, definitions.text());
      }
    }
    return schemacpp::Json{.text = reduced->text()};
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
  [[nodiscard]] Result<ObjectText> node(const Node& schema, const std::string& path) {
    const std::string_view choice = schema.find("anyOf") ? "anyOf" : "oneOf";
    const auto choices = schema.find(choice);
    const auto reference = schema.find("$ref");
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
      if (accepted(keyword, value) && (!choices || keyword == "title")) {
        reduced.add(keyword, value.to_json().text);
        typed = typed || keyword == "type" || keyword == "enum" || keyword == "const";
      } else {
        sentences.append(sentence(keyword, value));
      }
    }
    auto built = choices     ? add_choices(reduced, "anyOf", *choices, path)
                 : reference ? add_reference(reduced, *reference, path)
                             : add_children(reduced, schema, path);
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
                                   const Node& choices, const std::string& path) {
    std::string list;
    for (const auto choice : choices.elements()) {
      auto value = node(choice, path);
      if (!value) {
        return std::unexpected(std::move(value.error()));
      }
      list.append(list.empty() ? "[" : ",").append(value->text());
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
    const auto name = target.rfind('/');
    const auto group = target.substr(0, name);
    if (target != "#" && group != "#/$defs" && group != "#/definitions") {
      return refuse(path, "has a $ref to something other than one of its definitions");
    }
    const auto [definition, added] = definitions_.try_emplace(target);
    if (target == "#" || (!added && definition->second.empty())) {
      return refuse(path, "contains itself, and Claude's structured outputs do not "
                          "accept a recursive schema; use a flat array whose items "
                          "name their parent");
    }
    if (added) {
      const auto schema = root_.at_pointer(target.substr(1));
      if (!schema) {
        return refuse(path, "has a $ref to a definition that does not exist");
      }
      auto value = node(*schema, path);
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
                                    const std::string& path) {
    if (has_type(schema, "object") || schema.find("properties")) {
      if (auto added = add_properties(reduced, schema, path); !added) {
        return added;
      }
    }
    if (has_type(schema, "array")) {
      return add_items(reduced, schema, path);
    }
    return {};
  }

  // Claude writes properties in schema order and cannot go back to an optional one it
  // passed, so the required ones come first. Within each group the author's order
  // holds, such as a reason before the verdict it leads to.
  template <typename Node>
  [[nodiscard]] Status add_properties(ObjectText& reduced, const Node& schema,
                                      const std::string& path) {
    const auto properties = schema.find("properties");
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
    const auto written = members_as_written(*properties);
    for (const auto required : {true, false}) {
      for (const auto& [name, property] : written) {
        if (requires_member(schema, name) != required) {
          continue;
        }
        auto value = node(property, std::format("{}.{}", path, name));
        if (!value) {
          return std::unexpected(std::move(value.error()));
        }
        members.add(name, value->text());
      }
    }
    reduced.add("properties", members.text());
    reduced.add("additionalProperties", "false");
    return {};
  }

  // The API has one schema for all items, so an item of a tuple may take the schema of
  // any position. The sentence for `prefixItems` tells the model which goes where.
  template <typename Node>
  [[nodiscard]] Status add_items(ObjectText& reduced, const Node& schema,
                                 const std::string& path) {
    const auto item = path + "[*]";
    if (const auto positions = schema.find("prefixItems")) {
      ObjectText items;
      auto added = add_choices(items, "anyOf", *positions, item);
      reduced.add("items", items.text());
      return added;
    }
    const auto items = schema.find("items");
    if (!items) {
      return refuse(item, "has no schema, and Claude's structured outputs cannot "
                          "express a value of any type; give it one");
    }
    auto value = node(*items, item);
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
    if (description.empty()) {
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

// Follows "Supported schemas" of OpenAI's structured outputs documentation.
template <typename Node> [[nodiscard]] bool strict_node(const Node& schema) {
  constexpr auto plain = std::to_array<std::string_view>(
      {"additionalProperties", "const", "description", "enum", "exclusiveMaximum",
       "exclusiveMinimum", "maxItems", "maxLength", "maximum", "minItems", "minLength",
       "minimum", "multipleOf", "pattern", "required", "type"});
  constexpr auto formats =
      std::to_array<std::string_view>({"date", "date-time", "duration", "email",
                                       "hostname", "ipv4", "ipv6", "time", "uuid"});
  if (schema.find("$ref")) {
    // The API refuses a keyword beside a reference.
    return schema.size() == 1;
  }
  if (!schema.find("type") && !schema.find("anyOf") && !schema.find("enum") &&
      !schema.find("const")) {
    return false;
  }
  if (has_type(schema, "array") && !schema.find("items")) {
    return false;
  }
  if (has_type(schema, "object")) {
    const auto properties = schema.find("properties");
    const auto additional = schema.find("additionalProperties");
    if (!additional || additional->boolean() != false ||
        (properties &&
         !std::ranges::all_of(properties->members(), [&schema](const auto& member) {
           return requires_member(schema, member.first);
         }))) {
      return false;
    }
  }
  return std::ranges::all_of(schema.members(), [&](const auto& member) {
    const auto& [keyword, value] = member;
    if (keyword == "properties" || keyword == "$defs") {
      return std::ranges::all_of(
          value.members(), [](const auto& child) { return strict_node(child.second); });
    }
    if (keyword == "anyOf") {
      return std::ranges::all_of(value.elements(),
                                 [](const auto& child) { return strict_node(child); });
    }
    if (keyword == "items") {
      return strict_node(value);
    }
    if (keyword == "format") {
      return std::ranges::contains(formats, value.string().value_or(""));
    }
    return std::ranges::contains(plain, keyword);
  });
}

} // namespace

Result<schemacpp::Json> claude_answer_schema(const schemacpp::Json& schema) {
  return parse_json_object(schema.text, ErrorCategory::invalid_argument,
                           "response format schema must be a valid JSON object")
      .and_then(
          [](const schemacpp::JsonView& view) { return ClaudeSchema{view}.reduce(); });
}

bool openai_accepts_strict(const schemacpp::Json& schema) {
  const auto view = schemacpp::JsonView::parse(schema);
  return view && has_type(*view, "object") && !view->find("anyOf") &&
         strict_node(*view);
}

} // namespace harnesscpp::detail
