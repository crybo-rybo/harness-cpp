#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Public C++26 API for the harness-cpp synchronous agent library.
namespace harnesscpp {

/// Wire protocol used by an Agent.
enum class ProviderDialect : std::uint8_t {
  /// Anthropic Messages API.
  anthropic,
  /// OpenAI-compatible Chat Completions API.
  openai_compatible,
};

/// Controls whether a provider may use its default reasoning behavior.
enum class ReasoningMode : std::uint8_t {
  /// Omit reasoning controls and use the provider or model default.
  provider_default,
  /// Request that reasoning be disabled (OpenAI-compatible dialect only).
  disabled,
};

/// Provider-neutral reason a model response stopped.
enum class FinishReason : std::uint8_t {
  /// The model completed normally.
  completed,
  /// The token limit or context window cut plain text short.
  length,
  /// Internal to the loop; a Reply never carries this value.
  tool_use,
  /// The provider supplied no recognized finish reason.
  unknown,
};

/// Returns the enumerator's name, such as "length".
[[nodiscard]] std::string_view to_string(FinishReason reason) noexcept;

/// Token usage reported by the provider, accumulated across all rounds of a run.
struct Usage {
  /// Tokens consumed by provider input, including cached and cache-write counts.
  std::uint64_t input_tokens{};
  /// Tokens emitted by provider output.
  std::uint64_t output_tokens{};
  /// Input tokens read from the provider's prompt cache.
  std::uint64_t cached_input_tokens{};
  /// Input tokens written to Anthropic's prompt cache. Always zero for OpenAI.
  std::uint64_t cache_write_input_tokens{};
};

/// Sampling parameters sent with each model request.
struct SamplingConfig {
  /// Optional sampling temperature ([0, 1] Anthropic, [0, 2] OpenAI-compatible).
  std::optional<double> temperature{};
  /// Optional nucleus-sampling probability ((0, 1] Anthropic, [0, 1] OpenAI).
  std::optional<double> top_p{};
  /// Optional output token limit. Required and nonzero for Anthropic; defaults to
  /// 4096. OpenAI-compatible sends `max_completion_tokens` when set.
  std::optional<std::uint32_t> max_tokens{4096};
  /// Optional sampling seed (OpenAI-compatible dialect only).
  std::optional<std::uint32_t> seed{};
};

/// Time bounds for blocking HTTP requests.
///
/// Enforced through libcurl easy-handle options (`CURLOPT_CONNECTTIMEOUT_MS`,
/// `CURLOPT_LOW_SPEED_LIMIT`/`CURLOPT_LOW_SPEED_TIME`, and `CURLOPT_TIMEOUT_MS`).
/// On libcurl builds without an asynchronous resolver (threaded resolver or c-ares),
/// synchronous DNS resolution may exceed `connect` or `transfer`.
struct TransportTimeouts {
  /// Maximum time allowed to establish a connection, including name resolution
  /// when libcurl uses an asynchronous resolver.
  std::chrono::milliseconds connect{10'000};
  /// Maximum time a response may stay below 1 byte/second before failing (rounded
  /// up to whole seconds, minimum 1 s, via libcurl's low-speed timer). A peer that
  /// trickles at least 1 byte/second satisfies this check; set `transfer` to cap
  /// total wall-clock duration.
  std::chrono::milliseconds idle{120'000};
  /// Optional total wall-clock limit for one HTTP transfer (including DNS, connect,
  /// and response streaming).
  std::optional<std::chrono::milliseconds> transfer{};
};

/// One HTTP header appended verbatim to every provider request.
struct HttpHeader {
  /// Non-empty RFC 7230 token.
  std::string name{};
  /// RFC 9110 field value (no control bytes other than horizontal tab).
  std::string value{};
};

/// Finite payload and memory limits enforced by an Agent.
///
/// Every limit must be nonzero; zero is rejected by Agent::create().
struct AgentLimits {
  /// Maximum bytes in one decoded server-sent event.
  std::size_t max_sse_event_bytes{std::size_t{256} * 1024};
  /// Maximum cumulative response bytes accepted for one HTTP transfer.
  std::size_t max_response_bytes{std::size_t{8} * 1024 * 1024};
  /// Maximum serialized argument bytes across a single tool call.
  std::size_t max_tool_arguments_bytes{std::size_t{1024} * 1024};
  /// Maximum serialized result bytes returned by one tool.
  std::size_t max_tool_result_bytes{std::size_t{4} * 1024 * 1024};
  /// Maximum payload bytes retained in the Agent's conversation, including
  /// system_prompt, committed history, and the staged exchange of an active run.
  std::size_t max_conversation_bytes{std::size_t{16} * 1024 * 1024};
};

/// Configuration for creating a synchronous Agent.
struct AgentConfig {
  /// Provider base URL or supported full endpoint.
  std::string base_url{};
  /// Provider credential. Required for Anthropic; optional for local OpenAI servers.
  std::string api_key{};
  /// Provider-specific model identifier.
  std::string model{};
  /// Wire protocol selected for this Agent.
  ProviderDialect dialect{ProviderDialect::openai_compatible};
  /// Optional system instructions sent at the start of every request.
  std::string system_prompt{};
  /// Sampling parameters sent with each model request.
  SamplingConfig sampling{};
  /// Reasoning behavior requested from the provider.
  ReasoningMode reasoning_mode{ReasoningMode::provider_default};
  /// Network time bounds for each blocking HTTP transfer.
  TransportTimeouts timeouts{};
  /// Payload and memory bounds.
  AgentLimits limits{};
  /// Maximum tool-call rounds permitted in one Agent::run() call. Must be nonzero.
  std::uint32_t max_tool_rounds{8};
  /// Maximum total tool calls permitted across all rounds of one Agent::run() call.
  /// Must be nonzero. A model batch exceeding the remaining call budget fails before
  /// any handler in that batch runs.
  std::uint32_t max_tool_calls_per_run{32};
  /// Whether HTTPS peer certificates are verified. Defaults to true.
  bool tls_verify_peer{true};
  /// Optional PEM CA bundle path used instead of libcurl's default trust store.
  std::string ca_bundle_path{};
  /// Optional proxy URL passed to libcurl.
  std::string proxy{};
  /// Extra HTTP headers appended verbatim after harness-cpp's own headers.
  std::vector<HttpHeader> extra_headers{};
};

/// Successful result of one synchronous Agent::run() call.
struct Reply {
  /// Final assistant text.
  std::string text{};
  /// Provider-neutral finish reason of the final model response.
  FinishReason finish_reason{FinishReason::unknown};
  /// Provider-reported token usage accumulated across all rounds in this run.
  Usage usage{};
  /// Sanitized provider request identifier for the final response, if any.
  std::string provider_request_id{};
  /// Tool rounds executed before the final response.
  std::uint32_t tool_round_count{};
  /// Total tool calls issued by the model across those rounds.
  std::uint32_t tool_call_count{};
};

} // namespace harnesscpp
