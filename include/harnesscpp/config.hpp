#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// Public C++26 API for the harness-cpp runtime.
namespace harnesscpp {

/// Selects the wire protocol used by a Harness.
enum class ProviderDialect : std::uint8_t {
  /// Anthropic Messages API.
  anthropic,
  /// The supported OpenAI-compatible Chat Completions subset.
  openai_compatible,
};

/// Controls whether a provider may use its default reasoning behavior.
enum class ReasoningMode : std::uint8_t {
  /// Omit reasoning controls and use the provider or model default.
  provider_default,
  /// Request that reasoning be disabled. Only the OpenAI-compatible dialect
  /// supports this; Harness::create() rejects it for the Anthropic dialect.
  disabled,
};

/// What a turn does when a model response requests tools past Config::max_tool_rounds.
enum class ToolRoundLimitPolicy : std::uint8_t {
  /// Fail the turn with ErrorCategory::max_tool_rounds and roll the Conversation
  /// back, discarding the rounds that already ran.
  fail,
  /// Complete the turn: commit the executed rounds and the final response's text,
  /// drop that response's tool-call blocks, and report
  /// FinishReason::tool_round_limit with the dropped calls in
  /// Completion::unexecuted_tool_calls.
  complete,
};

/// Sampling parameters sent with each model request.
///
/// Values are validated for the selected provider dialect: Config::sampling by
/// Harness::create(), ConversationConfig::sampling by Harness::send().
struct SamplingConfig {
  /// Optional sampling temperature.
  ///
  /// When unset, the field is omitted from provider requests so the provider,
  /// server, or model default applies. When set, its valid range is dialect-specific:
  /// `[0, 1]` for the Anthropic dialect and `[0, 2]` for the OpenAI-compatible
  /// dialect. Current Claude models reject any value, so leave it unset for them.
  std::optional<double> temperature{};
  /// Optional nucleus-sampling probability. Current Claude models reject it too.
  std::optional<double> top_p{};
  /// Optional maximum number of output tokens requested from the provider. A
  /// reasoning model's reasoning counts toward it.
  ///
  /// Plain text cut off at the limit completes with FinishReason::length. A response
  /// that the limit leaves unusable, such as half a tool call, fails the turn with
  /// ErrorCategory::resource_limit.
  ///
  /// Unset by default on a standalone SamplingConfig so a ConversationConfig::sampling
  /// override inherits Config::sampling.max_tokens unless it sets one; Config::sampling
  /// defaults max_tokens to 4096. The Anthropic Messages API requires this field, so
  /// the Anthropic dialect rejects an unset effective value. It is optional for the
  /// OpenAI-compatible dialect, which sends it as `max_completion_tokens` when set and
  /// omits it when unset so the server default applies. Zero is rejected by both
  /// dialects.
  std::optional<std::uint32_t> max_tokens{};
  /// Optional sampling seed, for repeatable experiments against one server.
  ///
  /// The OpenAI-compatible dialect sends it as `seed` when set and omits the field
  /// when unset. The Anthropic Messages API has no seed, so the Anthropic dialect
  /// rejects a set value rather than drop it silently. Repeatability is the
  /// server's to provide, not harness-cpp's: the same seed, model, prompt, and sampling
  /// values often reproduce an output on one server, but servers treat the seed as
  /// best-effort, and nothing carries across models, servers, or their versions.
  std::optional<std::uint32_t> seed{};
};

/// Retry limits and exponential-backoff settings for transient failures.
struct RetryPolicy {
  /// Maximum number of attempts for one model request, including the first attempt.
  std::uint32_t max_attempts{3};
  /// Backoff before the second attempt.
  std::chrono::milliseconds initial_backoff{250};
  /// Maximum backoff harness-cpp chooses between attempts. A longer delay that the
  /// server asks for with `Retry-After` is waited out in full.
  std::chrono::milliseconds max_backoff{10'000};
  /// Maximum elapsed retry window for one model request, counted from its first
  /// attempt. When the next attempt would start after it, the turn fails at once;
  /// Error::retry_after then holds the delay the server asked for, if any.
  std::chrono::milliseconds max_elapsed{30'000};
  /// Fractional random variation applied to calculated backoffs.
  double jitter_ratio{0.2};
};

/// Time bounds for network operations.
struct TransportTimeouts {
  /// Maximum time allowed to establish a connection, including name resolution.
  std::chrono::milliseconds connect{10'000};
  /// Maximum time the response may stay silent. The transfer fails when no bytes
  /// arrive for this long, including while waiting for the first byte. Curl applies
  /// this in whole seconds; sub-second values round up to one second. Curl compares
  /// a rolling average rather than a strict gap, so a stall is reported some seconds
  /// after this bound rather than exactly at it.
  ///
  /// Local servers can spend minutes processing a long prompt before the first
  /// token; raise this bound for that deployment rather than disabling it.
  std::chrono::milliseconds idle{120'000};
  /// Optional maximum time for one whole HTTP transfer. Unset means the transfer is
  /// bounded only by `idle`, `connect`, and the configured byte limits, which is the
  /// right default for streaming responses of unknown length.
  std::optional<std::chrono::milliseconds> transfer{};
};

/// Memory and admission limits applied by a Harness.
///
/// Every limit must be nonzero; zero is rejected by Harness::create().
struct ResourceLimits {
  /// Maximum accepted turns that may be active or queued in one Harness.
  std::size_t max_pending_turns{64};
  /// Maximum model requests in flight at once in one Harness. Further requests wait
  /// and go out first come, first served. A turn that waits for a retry or for a tool
  /// takes no place. Lower it for a server that answers one request at a time: a
  /// request that waits inside such a server uses up TransportTimeouts::idle.
  std::size_t max_concurrent_requests{4};
  /// Maximum bytes in one decoded server-sent event.
  std::size_t max_sse_event_bytes{std::size_t{256} * 1024};
  /// Maximum cumulative response bytes accepted for one HTTP transfer.
  std::size_t max_response_bytes{std::size_t{8} * 1024 * 1024};
  /// Maximum serialized argument bytes across a tool call.
  std::size_t max_tool_arguments_bytes{std::size_t{1024} * 1024};
  /// Maximum serialized result bytes returned by one tool.
  std::size_t max_tool_result_bytes{std::size_t{4} * 1024 * 1024};
  /// Maximum queued callback payload bytes retained for one turn: the text
  /// deltas, tool-call batches, and error diagnostics awaiting delivery.
  /// Completion payloads are charged to max_conversation_bytes instead, so a
  /// completion that fits the Conversation limit is always deliverable. At least
  /// 4096, of which 2048 are kept for the diagnostic of a failed turn.
  std::size_t max_queued_event_bytes_per_turn{std::size_t{2} * 1024 * 1024};
  /// Maximum Conversation payload bytes, including the system prompt, text, tool
  /// identifiers and names, and serialized arguments/results. JSON envelope syntax
  /// and allocator overhead are excluded. The limit covers committed history plus
  /// the pending exchange and is checked by the Harness, not by from_json(). Claude's
  /// intra-turn reasoning is bounded separately up to the remaining turn budget so it
  /// does not take committed bytes from tool results or completions, and is dropped at
  /// the end of the turn. Conversation::keep_last_turns() makes room.
  std::size_t max_conversation_bytes{std::size_t{16} * 1024 * 1024};
};

/// One HTTP request header appended verbatim to every provider request.
struct HttpHeader {
  /// Header name. Must be a non-empty RFC 7230 token.
  std::string name{};
  /// Header value. Must contain no control characters other than tab.
  std::string value{};
};

/// Complete configuration used to create a Harness.
///
/// This is a designated-initializer-friendly value type. Changing dialects or pointing
/// at a local OpenAI-compatible server requires configuration changes only.
struct Config {
  /// Provider base URL or supported full endpoint.
  std::string base_url{};
  /// Provider credential. May be empty for an unauthenticated local server.
  std::string api_key{};
  /// Provider-specific model identifier. A ConversationConfig can name another.
  std::string model{};
  /// Wire protocol selected for this Harness.
  ProviderDialect dialect{ProviderDialect::anthropic};
  /// Sampling parameters; max_tokens defaults to 4096. A ConversationConfig can
  /// override individual fields.
  SamplingConfig sampling{.max_tokens = 4096};
  /// Reasoning behavior requested from the provider.
  ReasoningMode reasoning_mode{ReasoningMode::provider_default};
  /// Whether requests ask Claude to cache their prompt, so that the next tool round or
  /// turn reads what it repeats at a tenth of the input price or less.
  ///
  /// Opt-in (`false` by default): what a request adds is written to the cache for five
  /// minutes at 1.25 times the input price. Enable it for multi-round or multi-turn
  /// Anthropic workloads whose prompts are followed up within five minutes, and leave
  /// it off for one-shot prompts or Anthropic-compatible endpoints that reject a
  /// top-level `cache_control`. Claude leaves a prompt below the model's minimum size
  /// uncached, at no extra cost.
  ///
  /// Only the Anthropic dialect supports this; Harness::create() and
  /// Harness::validate() reject `prompt_caching = true` with the OpenAI-compatible
  /// dialect, whose servers cache on their own. Usage reports what was read and
  /// written.
  bool prompt_caching{false};
  /// Retry behavior for transient pre-output failures.
  RetryPolicy retry{};
  /// Network time bounds.
  TransportTimeouts timeouts{};
  /// Admission and memory limits.
  ResourceLimits limits{};
  /// Maximum tool-call rounds in one turn.
  std::uint32_t max_tool_rounds{8};
  /// Maximum tool calls dispatched to handlers in one turn, across every round.
  ///
  /// max_tool_rounds cannot bound this on its own, because one response may request
  /// many calls. Once the budget is exhausted, follow-up requests
  /// disable further tool calls at the wire level (`tool_choice: "none"` for
  /// OpenAI-compatible, `{"type": "none"}` for Anthropic) while keeping the declared
  /// tools intact for conversation history; an endpoint that rejects `tool_choice:
  /// "none"` will fail the follow-up request and roll back the turn. Calls past the
  /// limit within a batch, or from a server that ignores the wire-level
  /// choice, are refused with a fixed model-visible message instead of running their
  /// handler, and the turn continues. Unset means unlimited; zero is rejected by
  /// Harness::create() and Harness::validate().
  std::optional<std::uint32_t> max_tool_calls_per_turn{};
  /// What happens when a response requests tools past max_tool_rounds.
  ///
  /// The default fails the turn, which rolls back every round that already ran even
  /// though their handlers already changed host state. ToolRoundLimitPolicy::complete
  /// keeps host state and history in agreement instead.
  ToolRoundLimitPolicy tool_round_limit{ToolRoundLimitPolicy::fail};
  /// Whether HTTPS peer certificates are verified.
  ///
  /// Disabling verification is intended only for explicitly trusted development
  /// endpoints.
  bool tls_verify_peer{true};
  /// Path to a PEM CA bundle used to verify the provider's certificate, for private
  /// or corporate CAs.
  ///
  /// Empty uses libcurl's default trust store. Supplying a bundle is the supported
  /// way to reach an internally signed endpoint; it does not require disabling
  /// tls_verify_peer.
  std::string ca_bundle_path{};
  /// Proxy URL passed to libcurl, for example "http://proxy.internal:3128".
  ///
  /// Empty leaves libcurl's default behavior, which honors the http_proxy family of
  /// environment variables.
  std::string proxy{};
  /// Headers appended verbatim to every request after the dialect's own headers.
  ///
  /// Names that collide with a harness-cpp-managed header are rejected by
  /// Harness::create() and Harness::validate().
  std::vector<HttpHeader> extra_headers{};
  /// For OpenAI-compatible servers that cannot combine tools and structured outputs.
  /// When a typed turn offers tools, wait until the model stops calling them or
  /// reaches a call or round limit, then request the answer without tools. This
  /// can cost an extra request. With no tools, the first request asks for the answer.
  bool defer_answer_format{false};
};

} // namespace harnesscpp
