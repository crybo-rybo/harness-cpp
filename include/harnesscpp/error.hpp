#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <harnesscpp/turn_id.hpp>
#include <optional>
#include <schemacpp/error.hpp>
#include <string>
#include <vector>

namespace harnesscpp {

/// Programmatic categories for harnesscpp-originated failures.
enum class ErrorCategory : std::uint8_t {
  /// Configuration or serialized state failed validation.
  invalid_config,
  /// An operation is invalid for the object's current state.
  invalid_state,
  /// A caller-supplied argument failed validation, including a duplicate tool name.
  invalid_argument,
  /// A Conversation already has a queued or active turn.
  busy,
  /// Provider authentication failed.
  authentication,
  /// The provider rejected the request because of a rate limit.
  rate_limit,
  /// A network or transport operation failed.
  network,
  /// Provider output violated the selected wire protocol.
  protocol,
  /// A configured admission, payload, or memory bound was exceeded.
  resource_limit,
  /// Tool dispatch, arguments, or results were invalid.
  tool,
  /// A turn requested more tool rounds than Config::max_tool_rounds permits.
  max_tool_rounds,
  /// The turn was cancelled cooperatively.
  cancelled,
};

/// Error value used across every public fallible operation.
///
/// Provider-supplied fields are sanitized before they reach this boundary. API keys,
/// auth headers, prompt content, and tool content are never intentionally included.
/// `model_message` is the one field a host fills itself, and harnesscpp forwards it
/// verbatim to the provider; the worker's API-key redaction runs on attempt errors,
/// not on tool results, so the host owns secret hygiene there.
struct Error {
  // Keep the scalar header together: Error is carried by value through expected
  // and event queues, so separating these fields adds padding to every instance.
  /// Programmatic category.
  ErrorCategory category{ErrorCategory::invalid_state};
  /// Whether retrying may succeed. harnesscpp retries automatically only before
  /// semantic output.
  bool retryable{false};
  /// HTTP status of the provider response that produced this error, or zero when
  /// the failure did not come from an HTTP response.
  std::uint16_t http_status{};
  /// One-based request attempt number, or zero when no request was attempted.
  std::uint32_t attempt{};
  /// Human-readable harnesscpp diagnostic.
  std::string message{};
  /// Sanitized provider diagnostic, when one is safe and available.
  std::string provider_detail{};
  /// Provider-requested retry delay, when supplied and valid.
  std::optional<std::chrono::milliseconds> retry_after{};
  /// Correlated turn, when the failure belongs to an accepted turn.
  std::optional<TurnId> turn_id{};
  /// Sanitized provider request identifier, when available.
  std::string provider_request_id{};
  /// Text a tool handler wants the model to see. Empty means the model receives
  /// harnesscpp's fixed diagnostic, "tool handler returned an error". Bounded by
  /// ResourceLimits::max_tool_result_bytes; a value too large for it is replaced by
  /// the generic "tool execution failed". schemacpp fills it for schema-derived
  /// decode failures; harnesscpp never fills it from exception text or from `message`.
  std::string model_message{};
  /// Decode and validation diagnostics forwarded from schemacpp, up to
  /// schemacpp::max_issues. These can describe a tool's private data when
  /// tool_stage is handler or supplier. Only model_message is for the model.
  /// Use schemacpp::json_pointer(issue.path) for an RFC 6901 pointer.
  std::vector<schemacpp::Issue> issues{};
  /// Bound tool invocation stage, or unspecified for other failures.
  schemacpp::ErrorStage tool_stage{};
  /// True when schemacpp omitted additional issues from the report.
  bool issues_truncated{};
  /// Parser error position relative to the JSON input being parsed, if available.
  std::optional<schemacpp::JsonLocation> json_location{};
};

/// Builds an ErrorCategory::tool error whose message reaches the model.
///
/// This is for the callables that return a harnesscpp::Result: a dynamic tool's handler
/// and a hand-written AnswerValidator. A reflected tool or a validator
/// (schemacpp::check or a [[= schemacpp::validator]] member function) returns a
/// schemacpp::Result instead, and refuses with `return schemacpp::fail(...)`,
/// which wraps schemacpp::tool_error() / schemacpp::rejection() in
/// `std::unexpected`. It takes the same two texts as this one, and harnesscpp gives its
/// error a category.
///
/// An empty `host_message` copies `model_message` into `Error::message`, so a
/// handler that wants one diagnostic writes it once.
/// @param model_message Text forwarded to the model inside the tool error result.
/// @param host_message Host-side diagnostic kept in Error::message; empty copies
/// model_message.
/// @return An ErrorCategory::tool error carrying both texts.
[[nodiscard]] Error tool_error(std::string model_message,
                               std::string host_message = {});

/// Reports a schemacpp failure as an ErrorCategory::tool error.
///
/// This preserves both messages, issues, stage, truncation flag and input
/// location, and files the failure as a tool error, which is what
/// harnesscpp does with the failure of a reflected tool. Use it in a callable that
/// returns a harnesscpp::Result and calls schemacpp itself: a dynamic tool's handler,
/// or a hand-written AnswerValidator, that decodes its JSON with
/// schemacpp::decode<T>() forwards a failure in one line, and the model reads
/// the same path-and-reason lines that a reflected tool would have given it.
/// @param error Failure of a schemacpp operation, such as a strict decode.
/// @return An ErrorCategory::tool error carrying the same texts and issues.
[[nodiscard]] Error tool_error(schemacpp::Error error);

/// Result of a fallible harnesscpp operation.
template <typename T> using Result = std::expected<T, Error>;

/// Result of a fallible operation that returns no value on success.
using Status = Result<void>;

} // namespace harnesscpp
