#include "kernel/kernel.hpp"

#include "kernel/json_text.hpp"

#include "kernel/error.hpp"

#include <algorithm>
#include <cstddef>
#include <schemacpp/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp::detail {
namespace {

// The OpenAI request nests each tool schema four levels down
// (tools[].function.parameters), one level deeper than ToolRegistry::to_json()
// and Anthropic requests. Enforcing the strictest bound where a schema enters
// rejects one that no request could encode while the caller can still fix it.
constexpr std::size_t max_schema_depth = schemacpp::max_json_depth - 4;

// The caller's failure, followed by why and where `input` stopped being JSON. This
// reads the text again, which only a rejection pays for.
[[nodiscard]] Error json_text_error(const std::string_view input,
                                    const ErrorCategory category,
                                    const std::string_view failure_message) {
  auto error = make_error(category, std::string{failure_message});
  if (const auto view = schemacpp::JsonView::parse(input); !view) {
    error.message.append(": ").append(view.error().message);
    error.json_location = view.error().location;
  }
  return error;
}

} // namespace

Status validate_json(const std::string_view input, const ErrorCategory category,
                     const std::string_view failure_message) {
  if (!schemacpp::is_valid_json(input)) {
    return std::unexpected(json_text_error(input, category, failure_message));
  }
  return {};
}

Status validate_json_object(const std::string_view input, const ErrorCategory category,
                            const std::string_view failure_message) {
  if (auto status = validate_json(input, category, failure_message); !status) {
    return status;
  }
  if (!json_root_is_object(input)) {
    return std::unexpected(make_error(category, std::string{failure_message}));
  }
  return {};
}

bool json_root_is_object(const std::string_view text) noexcept {
  const auto first = text.find_first_not_of(" \t\n\r");
  return first != std::string_view::npos && text[first] == '{';
}

Result<schemacpp::JsonView>
parse_json_object(const std::string_view text, const ErrorCategory category,
                  const std::string_view failure_message,
                  const schemacpp::JsonParseOptions options) {
  auto view = schemacpp::JsonView::parse(text, options);
  if (!view) {
    // The upstream diagnostic includes the key, which may contain model output.
    auto error = make_error(category, std::string{failure_message});
    error.json_location = view.error().location;
    const bool duplicate =
        view.error().json_error == schemacpp::JsonErrorKind::duplicate_key;
    error.message.append(": ").append(duplicate ? "duplicate object key"
                                                : view.error().message);
    if (duplicate && error.json_location) {
      error.message.append(" at line ")
          .append(std::to_string(error.json_location->line))
          .append(", column ")
          .append(std::to_string(error.json_location->column));
    }
    return std::unexpected(std::move(error));
  }
  if (!view->is_object()) {
    return std::unexpected(make_error(category, std::string{failure_message}));
  }
  return std::move(*view);
}

Result<schemacpp::Json> compact_schema(const std::string_view text,
                                       const std::string_view subject) {
  const auto schema =
      parse_json_object(text, ErrorCategory::invalid_argument,
                        std::string{subject}.append(" must be a valid JSON object"));
  if (!schema) {
    return std::unexpected(schema.error());
  }
  if (schema->depth() > max_schema_depth) {
    return std::unexpected(make_error(
        ErrorCategory::invalid_argument,
        std::string{subject}.append(" nests arrays and objects too deeply")));
  }
  // compact_json() accepts whatever parse() does, so the text is always there.
  return schemacpp::Json{.text = schemacpp::compact_json(text).value_or("{}")};
}

namespace {

// A shared definition can be reached by exponentially many paths. Its verdict
// depends on the remaining depth, so check it once per depth, not once per path.
using CheckedReferences = std::set<std::pair<std::string_view, std::size_t>>;

template <typename Node>
[[nodiscard]] bool describes_object(const schemacpp::JsonView& root, const Node& node,
                                    const std::size_t depth,
                                    CheckedReferences& checked) {
  if (depth > 32 || !node.is_object()) {
    return false;
  }
  if (const auto reference = node.find("$ref")) {
    const auto target = reference->string();
    if (!target || !target->starts_with("#/")) {
      return false;
    }
    // Descendants always have greater depth and a failure ends the whole walk.
    // A repeated pair therefore belongs to a branch that already succeeded.
    if (!checked.insert({*target, depth}).second) {
      return true;
    }
    const auto resolved = root.at_pointer(target->substr(1));
    return resolved && describes_object(root, *resolved, depth + 1, checked);
  }
  if (const auto choices =
          node.find("anyOf") ? node.find("anyOf") : node.find("oneOf")) {
    return choices->is_array() && !choices->empty() &&
           std::ranges::all_of(choices->elements(), [&](const auto& branch) {
             return describes_object(root, branch, depth + 1, checked);
           });
  }
  if (const auto type = node.find("type")) {
    if (const auto name = type->string()) {
      return *name == "object";
    }
    if (type->is_array() && type->size() == 1) {
      const auto first = type->at(0);
      return first && first->string() == "object";
    }
  }
  return false;
}

} // namespace

bool schema_describes_object(const schemacpp::JsonView& root) {
  CheckedReferences checked;
  return describes_object(root, root, 0, checked);
}

schemacpp::Json make_json_error_object(const std::string_view message) {
  std::string text{"{\"error\":"};
  text.append(schemacpp::escape_json_string(message));
  text.push_back('}');
  return schemacpp::Json{.text = std::move(text)};
}

} // namespace harnesscpp::detail
