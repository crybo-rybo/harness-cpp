#pragma once

// Small helpers both dialect adapters need. The two stream state machines stay
// independent; only the pieces that are byte-for-byte identical live here.
//
// Request wire structs. Each request encoder describes its body as reflected
// aggregates and encodes them with schemacpp, which writes keys in
// canonical order whatever the declaration order and strings with the canonical
// escapes. The structs borrow every byte they write: text through
// std::string_view, and stored JSON payloads through `const Json&` members, which
// the codec validates with one allocation-free scan and splices verbatim. The
// borrowed Config, ModelRequest, and literals all outlive the encode.

#include "core/provider.hpp"
#include "core/schemacpp.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "kernel/transport/transport.hpp"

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

// Text an encoder builds instead of borrowing, owned for the length of one encode. A
// deque never moves an element it already holds, so each view into it stays valid.
using OwnedText = std::deque<std::string>;

// What the model reads as a tool's result: the text itself when the result is a JSON
// string, whose quotes and escapes would only be noise, and the JSON otherwise.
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

// `"strict":true` on a tool that asks for it. The member is left out otherwise, since
// not every compatible server knows it.
using StrictFlag = std::optional<schemacpp::literal<true>>;

[[nodiscard]] constexpr StrictFlag strict_flag(const bool strict) noexcept {
  return strict ? StrictFlag{std::in_place} : std::nullopt;
}

// The request's tools as the dialect's wire tools. `append` checks one tool and
// appends its wire form. A request without tools yields nullopt rather than an empty
// list.
template <typename Tool, typename Append>
[[nodiscard]] Result<std::optional<std::vector<Tool>>>
encode_tools(const ModelRequest& request, const Append& append) {
  if (!request.tools || request.tools->empty()) {
    return std::nullopt;
  }
  std::vector<Tool> encoded{};
  encoded.reserve(request.tools->size());
  for (const auto& tool : *request.tools) {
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

// Config is validated at Harness::create, and what a Conversation replaces at send(),
// so the adapters build the request without re-checking endpoint, auth, or sampling
// bounds. The host's verbatim extra headers follow the dialect's own; validation
// has already rejected any name that collides with a harness-cpp-managed header, so the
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

// Keep embedded schemas and tool inputs byte for byte. Typed sampling values
// use the codec's default canonical number spelling.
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

// Decodes a provider payload with schemacpp. A shape its codec rejects
// is a protocol error naming the path; the path holds only declared keys and
// indices, never provider text.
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

// The identifiers of a provider's `error` object. Provider error bodies and
// request identifiers are diagnostics read best-effort: default_on_error makes
// each member independently optional, so one of the wrong kind reads as absent
// without failing its event or hiding its siblings. `code` is a string token or,
// from some OpenAI-compatible servers, a number.
struct[[
  = schemacpp::ignore_unknown, = schemacpp::skip_null, = schemacpp::default_on_error
]] ProviderErrorBody {
  std::optional<std::string> type;
  std::optional<std::variant<std::string, std::uint64_t>> code;
};

// The sanitized `type` of an error body, or nullopt when it is absent or unsafe.
[[nodiscard]] inline std::optional<std::string>
error_type(const std::optional<ProviderErrorBody>& error) {
  return error && error->type ? sanitize_error_token(*error->type) : std::nullopt;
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
// retryable, and the detail carries the namespaced, already-sanitized token. The
// payload is the whole error event, which also holds the provider's explanation.
[[nodiscard]] inline Error provider_error(const ErrorCategory category,
                                          const std::string_view message,
                                          std::string detail,
                                          const schemacpp::JsonView& payload) {
  const auto retryable =
      category == ErrorCategory::rate_limit || category == ErrorCategory::network;
  Error error = make_error(category, std::string{message}, retryable);
  error.provider_detail = std::move(detail);
  error.provider_message = transport_policy::provider_message(payload);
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
// destination past the configured budget. Nothing here checks that the arguments are
// JSON: only TurnMachine does, because it also knows whether the token limit cut
// them short.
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
