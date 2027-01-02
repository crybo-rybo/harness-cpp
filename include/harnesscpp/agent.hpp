#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/events.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool_registry.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp {

/// Finite payload and memory limits enforced by a synchronous Agent.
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
  /// Maximum payload bytes retained in the Agent's conversation, including the
  /// system prompt, committed history, and the staged exchange of an active run.
  std::size_t max_conversation_bytes{std::size_t{16} * 1024 * 1024};
};

/// Configuration for creating a synchronous Agent.
struct AgentConfig {
  /// Provider base URL or supported full endpoint.
  std::string base_url{};
  /// Provider credential. Required for Anthropic; may be empty for an
  /// unauthenticated local OpenAI-compatible server.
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
  /// Must be nonzero. A model batch that exceeds the remaining call budget fails
  /// before any handler in that batch runs.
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

/// Synchronous single-conversation agent that runs HTTP, streaming callbacks, and
/// tools on the caller's thread.
///
/// One Agent owns its configuration, tools, and conversation history. A follow-up
/// run() continues the conversation; reset() clears history while keeping
/// instructions, model, and tools. Failure leaves committed history unchanged.
///
/// Callers must serialize access to an Agent and must not mutate the Agent or its
/// ToolRegistry (for example by calling tools().add(), reset(), or moving or
/// destroying the Agent) while run() is executing, including from inside a tool
/// handler or text callback.
class Agent final {
public:
  /// Validates `config`, initializes the HTTP client, and constructs an Agent.
  [[nodiscard]] static Result<Agent> create(AgentConfig config,
                                            ToolRegistry tools = {});

  ~Agent();

  Agent(Agent&& other) noexcept;
  Agent& operator=(Agent&& other) noexcept;

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  /// Returns the Agent's tool registry. Do not mutate while run() is active.
  [[nodiscard]] ToolRegistry& tools() noexcept;
  [[nodiscard]] const ToolRegistry& tools() const noexcept;

  /// Sends `user_message` and runs the model/tool loop to completion on this thread.
  /// Must not be called concurrently on the same Agent, and handlers must not mutate
  /// the Agent or its tools() during execution.
  [[nodiscard]] Result<Reply> run(std::string_view user_message);

  /// Sends `user_message` and delivers streamed assistant text deltas to `on_text` on
  /// this thread while decoding each response, before the HTTP transfer completes.
  ///
  /// The view passed to `on_text` is borrowed only for that invocation. An empty
  /// callback behaves identically to the one-argument run().
  ///
  /// On error (including refusal, truncation, network/protocol failure, or a thrown
  /// callback exception), committed history remains unchanged, but already-delivered
  /// text deltas and executed tool effects cannot be undone and the run is never
  /// automatically replayed. Any exception thrown by `on_text` is contained before
  /// returning to libcurl, aborts the run with an error, invokes no further tools or
  /// requests, and leaves committed history unchanged.
  [[nodiscard]] Result<Reply>
  run(std::string_view user_message,
      std::move_only_function<void(std::string_view)> on_text);

  /// Clears committed conversation history while keeping configuration and tools.
  void reset() noexcept;

  /// Returns committed conversation messages in chronological order.
  [[nodiscard]] const std::vector<Message>& messages() const noexcept;

private:
  Agent(AgentConfig config, ToolRegistry tools) noexcept;

  AgentConfig config_{};
  ToolRegistry tools_{};
  std::vector<Message> history_{};
  bool active_{false};
};

} // namespace harnesscpp
