#pragma once

#include "error.hpp"
#include "http.hpp"
#include "json_text.hpp"
#include "providers/provider.hpp"
#include "tool_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <harnesscpp/config.hpp>
#include <memory>
#include <optional>
#include <schemacpp/annotations.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

[[nodiscard]] std::unique_ptr<ProviderAdapter> make_anthropic_adapter();
[[nodiscard]] std::unique_ptr<ProviderAdapter> make_openai_adapter();

[[nodiscard]] inline std::unexpected<Error> err(const ErrorCategory category,
                                                std::string message) {
  return std::unexpected(make_error(category, std::move(message)));
}

template <class Encode>
[[nodiscard]] Status for_each_request_message(const ModelRequest& request,
                                              Encode&& encode) {
  for (const auto& message : request.history) {
    if (auto status = encode(message); !status) {
      return status;
    }
  }
  for (const auto& message : request.messages) {
    if (auto status = encode(message); !status) {
      return status;
    }
  }
  return {};
}

// Temporary strings built during one request encode; deque keeps views stable.
using OwnedText = std::deque<std::string>;

// Unquotes a JSON string tool result for the model, or sends non-string JSON verbatim.
[[nodiscard]] inline Result<std::string_view>
tool_result_content(const schemacpp::Json& result, OwnedText& owned) {
  const auto first = result.text.find_first_not_of(" \t\n\r");
  if (first != std::string_view::npos && result.text[first] == '"') {
    const auto value = schemacpp::JsonView::parse(result.text);
    if (!value) {
      auto error =
          make_error(ErrorCategory::invalid_config,
                     "tool result must be valid JSON: " + value.error().message);
      error.json_location = value.error().location;
      return std::unexpected(std::move(error));
    }
    const auto decoded = value->string();
    if (!decoded) {
      return err(ErrorCategory::invalid_config, "tool result must be valid JSON");
    }
    return owned.emplace_back(*decoded);
  }
  if (auto status = validate_json(result.text, ErrorCategory::invalid_config,
                                  "tool result must be valid JSON");
      !status) {
    return std::unexpected(std::move(status.error()));
  }
  return result.text;
}

using StrictFlag = std::optional<schemacpp::literal<true>>;

[[nodiscard]] constexpr StrictFlag strict_flag(const bool strict) noexcept {
  return strict ? StrictFlag{std::in_place} : std::nullopt;
}

template <typename Tool, typename Append>
[[nodiscard]] Result<std::optional<std::vector<Tool>>>
encode_tools(const ModelRequest& request, const Append& append) {
  if (request.tools.empty()) {
    return std::nullopt;
  }
  std::vector<Tool> encoded{};
  encoded.reserve(request.tools.size());
  for (const auto& tool : request.tools) {
    if (auto status = append(encoded, tool); !status) {
      return std::unexpected(std::move(status.error()));
    }
  }
  return encoded;
}

[[nodiscard]] inline std::string
endpoint_url(std::string configured, const std::string_view full_path,
             const std::string_view version_prefix = {}) {
  while (!configured.empty() && configured.back() == '/') {
    configured.pop_back();
  }
  if (configured.ends_with(full_path)) {
    return configured;
  }
  if (!version_prefix.empty() && configured.ends_with(version_prefix)) {
    configured.append(full_path.substr(version_prefix.size()));
    return configured;
  }
  configured.append(full_path);
  return configured;
}

[[nodiscard]] inline HttpRequest
build_http_request(const AgentConfig& config, std::string url,
                   std::vector<HttpHeader> headers, std::string body,
                   const std::string_view provider_namespace) {
  headers.insert(headers.end(), config.extra_headers.begin(),
                 config.extra_headers.end());
  return HttpRequest{
      .url = std::move(url),
      .headers = std::move(headers),
      .body = std::move(body),
      .provider_namespace = std::string{provider_namespace},
      .tls_verify_peer = config.tls_verify_peer,
      .ca_bundle_path = config.ca_bundle_path,
      .proxy = config.proxy,
      .timeouts = config.timeouts,
      .max_response_bytes = config.limits.max_response_bytes,
  };
}

[[nodiscard]] inline Status embedded_object_root(const std::string_view text,
                                                 const std::string_view message) {
  if (!json_root_is_object(text)) {
    return err(ErrorCategory::invalid_config, std::string{message});
  }
  return {};
}

template <typename Body>
[[nodiscard]] Result<std::string> encode_request_body(const Body& body,
                                                      const std::string_view dialect) {
  std::string text;
  const auto encoded =
      schemacpp::encode_into(body, text, {.json = schemacpp::JsonSpelling::verbatim});
  if (!encoded) {
    return err(
        ErrorCategory::invalid_config,
        describe_codec_failure(std::string{dialect} + " request", encoded.error()));
  }
  return text;
}

[[nodiscard]] inline std::optional<std::string>
sanitize_error_token(const std::string_view value) {
  constexpr std::size_t maximum_bytes = 96;
  if (value.size() > maximum_bytes || !http_policy::valid_provider_token(value)) {
    return std::nullopt;
  }
  return std::string{value};
}

[[nodiscard]] inline Result<schemacpp::JsonView>
parse_payload(const std::string_view data, const std::string_view dialect) {
  auto root = schemacpp::JsonView::parse(data);
  if (!root) {
    auto error = make_error(
        ErrorCategory::protocol,
        describe_codec_failure(std::string{dialect} + " SSE data", root.error()));
    error.json_location = root.error().location;
    return std::unexpected(std::move(error));
  }
  return std::move(*root);
}

template <typename Payload>
[[nodiscard]] Result<Payload> decode_payload(const schemacpp::JsonView& view,
                                             const std::string_view dialect) {
  auto decoded = schemacpp::decode<Payload>(view);
  if (!decoded) {
    return err(
        ErrorCategory::protocol,
        describe_codec_failure(std::string{dialect} + " stream data", decoded.error()));
  }
  return std::move(*decoded);
}

struct[[
  = schemacpp::ignore_unknown, = schemacpp::skip_null, = schemacpp::default_on_error
]] ProviderErrorBody {
  std::optional<std::string> type;
  std::optional<std::variant<std::string, std::uint64_t>> code;
};

[[nodiscard]] inline std::optional<std::string>
error_type(const std::optional<ProviderErrorBody>& error) {
  return error && error->type ? sanitize_error_token(*error->type) : std::nullopt;
}

[[nodiscard]] inline ErrorCategory
error_category(const std::string_view token) noexcept {
  if (token == "authentication_error" || token == "permission_error") {
    return ErrorCategory::authentication;
  }
  if (token == "rate_limit_error") {
    return ErrorCategory::rate_limit;
  }
  if (token == "overloaded_error" || token == "api_error") {
    return ErrorCategory::network;
  }
  return ErrorCategory::protocol;
}

[[nodiscard]] inline Error provider_error(const ErrorCategory category,
                                          const std::string_view message,
                                          std::string detail,
                                          const schemacpp::JsonView& payload) {
  const auto retryable =
      category == ErrorCategory::rate_limit || category == ErrorCategory::network;
  Error error = make_error(category, std::string{message}, retryable);
  error.provider_detail = std::move(detail);
  error.provider_message = http_policy::provider_message(payload);
  return error;
}

template <typename Dialect>
[[nodiscard]] Result<Dialect*> begin_event(ProviderDecodeState& state,
                                           const std::string_view dialect_name) {
  if (state.completed) {
    return err(ErrorCategory::protocol,
               std::string{dialect_name} +
                   " stream emitted data after its terminal event");
  }
  if (std::holds_alternative<std::monostate>(state.dialect)) {
    state.dialect.template emplace<Dialect>();
  }
  auto* decode = std::get_if<Dialect>(&state.dialect);
  if (decode == nullptr) {
    return err(ErrorCategory::protocol,
               std::string{dialect_name} +
                   " stream received decode state owned by another dialect");
  }
  return decode;
}

inline void complete_response(ProviderDecodeState& state,
                              std::vector<ProviderEvent>& out) {
  state.completed = true;
  out.push_back(ProviderCompleted{.response = std::move(state.response)});
}

inline void append_text_delta(std::string& dst, std::string text,
                              std::vector<ProviderEvent>& out) {
  dst.append(text);
  out.push_back(ProviderTextDelta{.text = std::move(text)});
}

[[nodiscard]] inline Status append_tool_arguments(std::string& destination,
                                                  const std::string_view fragment,
                                                  const std::size_t limit,
                                                  const std::string_view message) {
  if (destination.size() > limit || fragment.size() > limit - destination.size()) {
    return err(ErrorCategory::resource_limit, std::string{message});
  }
  destination.append(fragment);
  return {};
}

} // namespace harnesscpp::detail
