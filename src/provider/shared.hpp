#pragma once

// Small helpers both dialect adapters need. The two stream state machines stay
// independent; only the pieces that are byte-for-byte identical live here.
//
// Request wire structs. Each request encoder describes its body as reflected
// aggregates and encodes them with Scrydantic, which writes keys in
// canonical order whatever the declaration order and strings with the canonical
// escapes. The structs borrow every byte they write: text through
// std::string_view, and stored JSON payloads through `const Json&` members, which
// the codec validates with one allocation-free scan and splices verbatim. The
// borrowed Config, ModelRequest, and literals all outlive the encode.

#include "core/provider.hpp"
#include "core/scrydantic.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "kernel/transport/transport.hpp"

#include <cstddef>
#include <expected>
#include <initializer_list>
#include <memory>
#include <optional>
#include <scry/config.hpp>
#include <scrydantic/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scry::detail {

[[nodiscard]] std::unique_ptr<ProviderAdapter> make_anthropic_adapter();
[[nodiscard]] std::unique_ptr<ProviderAdapter> make_openai_adapter();

[[nodiscard]] inline std::unexpected<Error> err(const ErrorCategory category,
                                                std::string message) {
  return std::unexpected(make_error(category, std::move(message)));
}

// Calls `encode` for the committed history, then for the turn's own messages,
// stopping at the first failure.
template <class Encode>
[[nodiscard]] Status for_each_request_message(const ModelRequest& request,
                                              Encode&& encode) {
  if (request.history) {
    for (const auto& message : *request.history) {
      if (auto status = encode(message); !status) {
        return status;
      }
    }
  }
  for (const auto& message : request.messages) {
    if (auto status = encode(message); !status) {
      return status;
    }
  }
  return {};
}

// Calls `encode` for every registered tool, then for a typed turn's response
// tool, stopping at the first failure. Both dialects offer the response tool
// last, so a request without one lists exactly the registered tools.
template <class Encode>
[[nodiscard]] Status for_each_request_tool(const ModelRequest& request,
                                           Encode&& encode) {
  if (request.tools) {
    for (const auto& tool : *request.tools) {
      if (auto status = encode(tool); !status) {
        return status;
      }
    }
  }
  if (request.response_tool) {
    return encode(*request.response_tool);
  }
  return {};
}

// The registered tools, then a typed turn's response tool, as the dialect's wire
// tools. `append` checks one tool and appends its wire form. A request without
// tools yields nullopt rather than an empty list.
template <typename Tool, typename Append>
[[nodiscard]] Result<std::optional<std::vector<Tool>>>
encode_tools(const ModelRequest& request, const Append& append) {
  const auto registered = request.tools ? request.tools->size() : 0U;
  if (registered == 0 && !request.response_tool) {
    return std::nullopt;
  }
  std::vector<Tool> encoded{};
  encoded.reserve(registered + 1U);
  auto status =
      for_each_request_tool(request, [&encoded, &append](const ToolDefinition& tool) {
        return append(encoded, tool);
      });
  if (!status) {
    return std::unexpected(std::move(status.error()));
  }
  return encoded;
}

template <typename Choice>
[[nodiscard]] constexpr std::optional<Choice>
resolve_tool_choice(const bool has_tools, const ModelRequest& request,
                    const std::string_view required_value,
                    const std::string_view none_value) noexcept {
  if (request.response_tool) {
    return Choice{required_value};
  }
  if (has_tools && request.disable_tools) {
    return Choice{none_value};
  }
  return std::nullopt;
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

// Config is immutable per Harness and validated once at Harness::create, so the
// adapters build the request without re-checking endpoint, auth, or sampling
// bounds. The host's verbatim extra headers follow the dialect's own; validation
// has already rejected any name that collides with a Scry-managed header, so the
// order is presentation only.
[[nodiscard]] inline TransportRequest
transport_request(const Config& config, std::string url,
                  std::vector<HttpHeader> headers, std::string body,
                  const std::string_view provider_namespace) {
  headers.insert(headers.end(), config.extra_headers.begin(),
                 config.extra_headers.end());
  return TransportRequest{
      .url = std::move(url),
      .headers = std::move(headers),
      .body = std::move(body),
      .provider_namespace = std::string{provider_namespace},
      .tls_verify_peer = config.tls_verify_peer,
      .ca_bundle_path = config.ca_bundle_path,
      .proxy = config.proxy,
      .timeouts = config.timeouts,
      .limits = config.limits,
  };
}

// A payload spliced through a `const Json&` member is scanned by the codec as it
// is written, so before the encode only its root is checked here.
[[nodiscard]] inline Status embedded_object_root(const std::string_view text,
                                                 const std::string_view message) {
  if (!json_root_is_object(text)) {
    return err(ErrorCategory::invalid_config, std::string{message});
  }
  return {};
}

// Writes a request body. Sampling numbers reach the body as canonical_json_number
// text, because the codec spells a double in std::to_chars' shortest form and the
// body is not canonicalized afterwards. A failure is a spliced payload that is not
// JSON, reported with its path.
template <typename Body>
[[nodiscard]] Result<std::string> encode_request_body(const Body& body,
                                                      const std::string_view dialect) {
  auto encoded = encode_text(body);
  if (!encoded) {
    return err(
        ErrorCategory::invalid_config,
        describe_codec_failure(std::string{dialect} + " request", encoded.error()));
  }
  return std::move(*encoded);
}

// Provider error identifiers reach Error::provider_detail, so only a bounded token
// of alphanumerics and underscores survives; anything else is dropped.
[[nodiscard]] inline std::optional<std::string>
sanitize_error_token(const std::string_view value) {
  constexpr std::size_t maximum_bytes = 96;
  if (value.size() > maximum_bytes || !transport_policy::valid_provider_token(value)) {
    return std::nullopt;
  }
  return std::string{value};
}

// Parses one SSE `data` payload. A rejection says why and where reading stopped, in
// the parser's fixed words and a position, so it holds no provider text.
[[nodiscard]] inline Result<scrydantic::JsonView>
parse_payload(const std::string_view data, const std::string_view dialect) {
  auto root = scrydantic::JsonView::parse(data);
  if (!root) {
    return err(
        ErrorCategory::protocol,
        describe_codec_failure(std::string{dialect} + " SSE data", root.error()));
  }
  return std::move(*root);
}

// Decodes a provider payload with Scrydantic. A shape its codec rejects
// is a protocol error naming the path; the path holds only declared keys and
// indices, never provider text.
template <typename Payload>
[[nodiscard]] Result<Payload> decode_payload(const scrydantic::JsonView& view,
                                             const std::string_view dialect) {
  auto decoded = scrydantic::decode<Payload>(view);
  if (!decoded) {
    return err(
        ErrorCategory::protocol,
        describe_codec_failure(std::string{dialect} + " stream data", decoded.error()));
  }
  return std::move(*decoded);
}

// The value at a member path, or nullopt when a step is missing or not an
// object. Provider error bodies and request identifiers are diagnostics read
// best-effort: each value is independently optional, and one of the wrong type
// reads as absent without failing its event or hiding its siblings. The codec
// decodes an object all or nothing, so these few reads use the view directly.
[[nodiscard]] inline std::optional<scrydantic::JsonView>
member_at(const scrydantic::JsonView& root,
          const std::initializer_list<std::string_view> path) {
  std::optional<scrydantic::JsonView> value{root};
  for (const auto key : path) {
    value = value->find(key);
    if (!value) {
      break;
    }
  }
  return value;
}

// The string at a member path, or nullopt when it is absent or not a string.
[[nodiscard]] inline std::optional<std::string_view>
string_at(const scrydantic::JsonView& root,
          const std::initializer_list<std::string_view> path) {
  const auto value = member_at(root, path);
  return value ? value->string() : std::nullopt;
}

// The sanitized string at `root.error.<field>`, or nullopt when it is absent,
// not a string, or unsafe.
[[nodiscard]] inline std::optional<std::string>
error_token(const scrydantic::JsonView& root, const std::string_view field) {
  return string_at(root, {"error", field}).and_then(sanitize_error_token);
}

// The error types both dialects share. A dialect with its own aliases checks
// those first and falls back to this.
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

// A provider-reported stream error: rate limits and server-side failures are
// retryable, and the detail carries the namespaced, already-sanitized token.
[[nodiscard]] inline Error provider_error(const ErrorCategory category,
                                          const std::string_view message,
                                          std::string detail) {
  const auto retryable =
      category == ErrorCategory::rate_limit || category == ErrorCategory::network;
  Error error = make_error(category, std::string{message}, retryable);
  error.provider_detail = std::move(detail);
  return error;
}

// Claims the shared decode state for one dialect. The terminal event moves the
// accumulated response out of the decode state, so every later event is refused
// before anything reads it again; a state another dialect already owns is
// refused too.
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

// begin_event rejects every later event once completed is set, so the
// accumulated response has no reader left and transfers to the terminal event.
inline void complete_response(ProviderDecodeState& state,
                              std::vector<ProviderEvent>& out) {
  state.completed = true;
  out.push_back(ProviderCompleted{.response = std::move(state.response)});
}

inline void append_text_delta(std::string& dst, std::string text,
                              ProviderDecodeState& state,
                              std::vector<ProviderEvent>& out) {
  dst.append(text);
  state.semantic_output_consumed = true;
  out.push_back(ProviderTextDelta{.text = std::move(text)});
}

// Appends a tool-argument fragment, rejecting it first when it would grow the
// destination past the configured budget.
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

[[nodiscard]] inline Status finalize_tool_arguments(std::string& arguments,
                                                    const std::string_view message) {
  if (arguments.empty()) {
    arguments = "{}";
  }
  return validate_json_object(arguments, ErrorCategory::protocol, message);
}

} // namespace scry::detail
