#pragma once

#include <functional>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool.hpp>
#include <string_view>
#include <vector>

namespace harnesscpp {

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

  ~Agent() = default;

  Agent(Agent&& other) noexcept;
  Agent& operator=(Agent&& other) noexcept;

  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  /// Returns the Agent's tool registry. Do not mutate while run() is active.
  [[nodiscard]] ToolRegistry& tools() noexcept { return tools_; }
  [[nodiscard]] const ToolRegistry& tools() const noexcept { return tools_; }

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
  void reset() noexcept { history_.clear(); }

  /// Returns committed conversation messages in chronological order.
  [[nodiscard]] const std::vector<Message>& messages() const noexcept {
    return history_;
  }

private:
  Agent(AgentConfig config, ToolRegistry tools) noexcept;

  AgentConfig config_{};
  ToolRegistry tools_{};
  std::vector<Message> history_{};
  bool active_{false};
};

} // namespace harnesscpp
