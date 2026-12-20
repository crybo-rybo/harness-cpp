#include "kernel/kernel.hpp"

#include "kernel/json_text.hpp"

#include "kernel/error.hpp"

#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace scry::detail {
namespace {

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
  // A valid document starts, after whitespace, with its root's first byte.
  if (!schemacpp::is_valid_json(input) || !json_root_is_object(input)) {
    return std::unexpected(json_text_error(input, category, failure_message));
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
    // The duplicate-key diagnostic quotes the key. A syntax-only scan on the
    // failure path distinguishes it without inspecting the diagnostic text.
    auto error = make_error(category, std::string{failure_message});
    error.json_location = view.error().location;
    const bool duplicate =
        options.reject_duplicate_keys && schemacpp::is_valid_json(text);
    error.message.append(": ").append(duplicate ? "duplicate object key"
                                                : view.error().message);
    return std::unexpected(std::move(error));
  }
  if (!view->is_object()) {
    return std::unexpected(make_error(category, std::string{failure_message}));
  }
  return std::move(*view);
}

Result<schemacpp::Json> canonicalize_json(const schemacpp::Json& json,
                                          const ErrorCategory category,
                                          const std::string_view failure_message) {
  const auto view = schemacpp::JsonView::parse(json);
  if (!view) {
    auto error = make_error(category,
                            std::string{failure_message} + ": " + view.error().message);
    error.json_location = view.error().location;
    return std::unexpected(std::move(error));
  }
  return view->to_json();
}

Result<schemacpp::Json>
canonicalize_json_object(const schemacpp::Json& json, const ErrorCategory category,
                         const std::string_view failure_message) {
  return parse_json_object(json.text, category, failure_message)
      .transform([](const schemacpp::JsonView& view) { return view.to_json(); });
}

schemacpp::Json make_json_error_object(const std::string_view message) {
  std::string text{"{\"error\":"};
  text.append(schemacpp::escape_json_string(message));
  text.push_back('}');
  return schemacpp::Json{.text = std::move(text)};
}

schemacpp::Json canonical_json_number(const double value) {
  return schemacpp::Json{.text = schemacpp::format_json_number(value)};
}

} // namespace scry::detail
