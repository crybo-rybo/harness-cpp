#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <harnesscpp/turn_id.hpp>
#include <optional>
#include <schemacpp/error.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp {

/// Programmatic categories for harness-cpp-originated failures.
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
  /// A configured admission, payload, or memory bound was exceeded, or the model
  /// reached its output token limit without a usable response.
  resource_limit,
  /// Tool dispatch, arguments, or results were invalid.
  tool,
  /// A turn requested more tool rounds than Config::max_tool_rounds permits.
  max_tool_rounds,
  /// The turn was cancelled cooperatively.
  cancelled,
  /// The model or a provider's safety filter declined the request. The turn is
  /// rolled back even if some text was streamed first.
  refused,
};

/// Returns the enumerator's name, such as "rate_limit".
/// @param category Category to name.
/// @return A string with static lifetime; "unknown" for a value outside the enum.
[[nodiscard]] std::string_view to_string(ErrorCategory category) noexcept;

/// Error value used across every public fallible operation.
///
/// Config::api_key is removed from every error that ends a turn. harness-cpp's own
/// text never includes auth headers, prompt content, or tool content, but
/// `provider_message` holds the provider's words, which may quote the request.
/// `model_message` is the one field a host fills itself, and harness-cpp forwards it
/// verbatim to the provider without redaction, so the host owns secret hygiene there.
struct Error {
  // Keep the scalar header together: Error is carried by value through expected
  // and event queues, so separating these fields adds padding to every instance.
  /// Programmatic category.
  ErrorCategory category{ErrorCategory::invalid_state};
  /// Whether retrying may succeed. harness-cpp retries automatically only before
  /// semantic output.
  bool retryable{false};
  /// HTTP status of the provider response that produced this error, or zero when
  /// the failure did not come from an HTTP response.
  std::uint16_t http_status{};
  /// One-based request attempt number, or zero when no request was attempted.
  std::uint32_t attempt{};
  /// Human-readable harness-cpp diagnostic.
  std::string message{};
  /// The provider's identifier for the error, prefixed with the dialect, such as
  /// "openai:not_found_error". Empty when the provider sent none that is a plain
  /// token.
  std::string provider_detail{};
  /// The provider's own explanation of a failed request, an error reported inside
  /// the stream, or a refusal. Empty when it sent none.
  ///
  /// This is untrusted text for a developer. It may quote parts of the request, so
  /// do not show it to end users or send it to a model as it is. harness-cpp removes
  /// invalid UTF-8 and control characters, replaces each Config::api_key with
  /// `[redacted]` (on token boundaries when the key is shorter than 8 characters, so
  /// a placeholder does not garble ordinary words), and keeps at most 1 KiB. Other
  /// secrets, such as those in Config::extra_headers, are not recognized.
  std::string provider_message{};
  /// Provider-requested retry delay, when supplied and valid.
  std::optional<std::chrono::milliseconds> retry_after{};
  /// Correlated turn, when the failure belongs to an accepted turn.
  std::optional<TurnId> turn_id{};
  /// Sanitized provider request identifier, when available.
  std::string provider_request_id{};
  /// Text a tool handler wants the model to see. Empty means the model receives
  /// harness-cpp's fixed diagnostic, "tool handler returned an error". Bounded by
  /// ResourceLimits::max_tool_result_bytes; a value too large for it is replaced by
  /// the generic "tool execution failed". schemacpp fills it for schema-derived
  /// decode failures, and harness-cpp for arguments that are not one usable JSON
  /// object. It never comes from exception text or from a handler's `message`.
  std::string model_message{};
  /// Decode and validation diagnostics forwarded from schemacpp, up to
  /// schemacpp::max_issues. These can describe a tool's private data when
  /// tool_stage is handler or supplier. Only model_message is for the model.
  /// Use schemacpp::json_pointer(issue.path) for an RFC 6901 pointer.
  std::vector<schemacpp::Issue> issues{};
  /// Tool invocation stage, or unspecified for other failures.
  schemacpp::ErrorStage tool_stage{};
  /// True when schemacpp omitted additional issues from the report.
  bool issues_truncated{};
  /// Parser error position relative to the JSON input being parsed, if available.
  std::optional<schemacpp::JsonLocation> json_location{};
};

/// Describes an error in one line for a log or a command-line program.
///
/// The line holds the category, the message, and whichever of the HTTP status,
/// provider detail, request identifier, and provider message are present:
/// `protocol: provider rejected the request (HTTP 404, openai:not_found_error,
/// request req_1): model "x" not found`. It ends with Error::provider_message, so it
/// is for developers and not for end users. The format may change; read the fields to
/// make decisions.
/// @param error Error to describe.
/// @return One line of text without a trailing line break.
[[nodiscard]] std::string describe(const Error& error);

/// Builds an ErrorCategory::tool error whose message reaches the model.
///
/// This is for the callables that return a harnesscpp::Result: a dynamic tool's handler
/// and a hand-written AnswerValidator. A reflected tool or a validator
/// (schemacpp::check or a [[= schemacpp::validator]] member function) returns a
/// schemacpp::Result instead, and refuses with `return schemacpp::fail(...)`,
/// which wraps schemacpp::tool_error() / schemacpp::rejection() in
/// `std::unexpected`. It takes the same two texts as this one, and harness-cpp gives
/// its error a category.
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
/// harness-cpp does with the failure of a reflected tool. Use it in a callable that
/// returns a harnesscpp::Result and calls schemacpp itself: a dynamic tool's handler,
/// or a hand-written AnswerValidator, that decodes its JSON with
/// schemacpp::decode<T>() forwards a failure in one line, and the model reads
/// the same path-and-reason lines that a reflected tool would have given it.
/// @param error Failure of a schemacpp operation, such as a strict decode.
/// @return An ErrorCategory::tool error carrying the same texts and issues.
[[nodiscard]] Error tool_error(schemacpp::Error error);

/// Result of a fallible harness-cpp operation.
template <typename T> using Result = std::expected<T, Error>;

/// Result of a fallible operation that returns no value on success.
using Status = Result<void>;

} // namespace harnesscpp
