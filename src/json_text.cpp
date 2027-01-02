#include "json_text.hpp"

#include "error.hpp"
#include "kernel.hpp"

#include <cstddef>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp::detail {
namespace {

// OpenAI requests nest tool schemas four levels down (tools[].function.parameters).
constexpr std::size_t max_schema_depth = schemacpp::max_json_depth - 4;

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
    // Avoid quoting the offending key, which may contain model output.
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
  return schemacpp::Json{.text = schemacpp::compact_json(text).value_or("{}")};
}

schemacpp::Json make_json_error_object(const std::string_view message) {
  std::string text{"{\"error\":"};
  text.append(schemacpp::escape_json_string(message));
  text.push_back('}');
  return schemacpp::Json{.text = std::move(text)};
}

} // namespace harnesscpp::detail
