#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <schemacpp/error.hpp>
#include <string>
#include <string_view>

namespace harnesscpp {

/// Programmatic categories for harness-cpp failures.
enum class ErrorCategory : std::uint8_t {
  /// Configuration failed validation.
  invalid_config,
  /// An operation is invalid for the object's current state, or a user callback
  /// threw an exception.
  invalid_state,
  /// A caller-supplied argument failed validation, including a duplicate tool name.
  invalid_argument,
  /// Provider authentication failed.
  authentication,
  /// The provider rejected the request because of a rate limit.
  rate_limit,
  /// A network, timeout, or server-side transport operation failed.
  network,
  /// Provider output violated the selected wire protocol or TLS verification failed.
  protocol,
  /// A configured payload, memory, or tool-call bound was exceeded, or the model
  /// reached its output token limit without a usable response.
  resource_limit,
  /// Tool dispatch, arguments, or results were invalid.
  tool,
  /// A run requested more tool rounds than AgentConfig::max_tool_rounds permits.
  max_tool_rounds,
  /// The model or provider safety filter declined the request.
  refused,
};

/// Returns the enumerator's name, such as "rate_limit".
[[nodiscard]] std::string_view to_string(ErrorCategory category) noexcept;

/// Error value returned by every fallible harness-cpp operation.
///
/// AgentConfig::api_key is redacted from every error leaving Agent::run().
/// `provider_message` holds cleaned untrusted provider text (up to 1 KiB) for
/// developer diagnostics; do not show it directly to end users or models.
struct Error {
  ErrorCategory category{ErrorCategory::invalid_state};
  /// Whether retrying the operation externally may succeed.
  bool retryable{false};
  /// HTTP status of the provider response that produced this error, or zero.
  std::uint16_t http_status{};
  /// Human-readable harness-cpp diagnostic.
  std::string message{};
  /// Sanitized provider error identifier prefixed with the dialect, such as
  /// "openai:not_found_error". Empty when unavailable.
  std::string provider_detail{};
  /// Sanitized provider explanation, truncated to 1 KiB with API keys redacted.
  std::string provider_message{};
  /// Sanitized provider request identifier, when available.
  std::string provider_request_id{};
  /// Parser error position relative to the JSON input being parsed, if available.
  std::optional<schemacpp::JsonLocation> json_location{};
};

/// Describes an error in one single-line string for logs or CLI output.
[[nodiscard]] std::string describe(const Error& error);

/// Result of a fallible harness-cpp operation.
template <typename T> using Result = std::expected<T, Error>;

/// Result of a fallible operation that returns no value on success.
using Status = Result<void>;

} // namespace harnesscpp
