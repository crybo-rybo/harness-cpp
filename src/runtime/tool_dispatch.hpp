#pragma once

#include "core/model.hpp"
#include "core/turn_events.hpp"
#include "runtime/queue.hpp"
#include "runtime/tool_registry_impl.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <harnesscpp/error.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string_view>
#include <type_traits>
#include <utility>

namespace harnesscpp::detail {

// What the model is told when a handler fails without publishing its own text,
// including when it throws. A throwing admission hook is told the same, so the
// model cannot tell the two apart.
inline constexpr std::string_view handler_failed_message =
    "tool handler returned an error";

// Invokes a host-supplied callable and swallows any escaping exception,
// returning std::nullopt when it throws so exception details never cross back
// to the model.
template <typename Fn>
[[nodiscard]] auto invoke_host_callable(Fn&& fn) noexcept
    -> std::optional<std::invoke_result_t<Fn>> {
  try {
    return std::invoke(std::forward<Fn>(fn));
  } catch (...) {
    return std::nullopt;
  }
}

// Thread-safe shared state backing a single deferred tool call's ToolReply<T>.
class DeferredReplyState final {
public:
  DeferredReplyState(TurnId turn_id, std::uint32_t round, std::uint32_t index,
                     std::size_t max_tool_result_bytes,
                     std::size_t max_deferred_error_bytes,
                     std::shared_ptr<std::atomic<std::size_t>> remaining_exchange_bytes,
                     std::stop_token cancel_token,
                     std::weak_ptr<EventQueue> events) noexcept;

  [[nodiscard]] bool active() const noexcept;
  [[nodiscard]] bool cancelled() const noexcept;
  [[nodiscard]] std::stop_token stop_token() const noexcept;

  bool resolve_json(schemacpp::Json value);
  bool resolve_error(Error error);
  bool resolve_unknown_exception();
  void drop() noexcept;

  // Transitions from in-handler execution to either an immediate inline outcome or
  // off-handler pending delivery. When still pending, moves `call` into this state
  // under the lock so no argument copy occurs.
  [[nodiscard]] std::optional<DeferredOutcome>
  finish_handler(ToolCallBlock& call, std::optional<Error> caught_exception,
                 bool caught_unknown);

  // Marks the state resolved without queueing, used when the turn was cancelled or
  // argument decoding failed before the call became pending.
  void abort() noexcept;

private:
  bool resolve_outcome(DeferredOutcome outcome);

  TurnId turn_id_{};
  ToolCallBlock call_{};
  std::uint32_t round_{};
  std::uint32_t index_{};
  std::size_t max_tool_result_bytes_{};
  std::size_t max_deferred_error_bytes_{};
  std::shared_ptr<std::atomic<std::size_t>> remaining_exchange_bytes_{};
  std::stop_token cancel_token_{};
  std::weak_ptr<EventQueue> events_{};

  mutable std::mutex mutex_{};
  bool in_handler_{true};
  bool resolved_{false};
  bool dropped_{false};
  std::optional<DeferredOutcome> inline_outcome_{};
};

// Stack-local context behind DeferredReplySource during a deferred dispatch.
struct DeferredReplySession {
  TurnId turn_id{};
  std::uint32_t round{};
  std::uint32_t index{};
  std::size_t max_tool_result_bytes{};
  std::size_t max_deferred_error_bytes{};
  std::size_t remaining_exchange_bytes{};
  std::shared_ptr<std::atomic<std::size_t>>* deferred_budget{};
  std::stop_source* cancel_source{};
  std::weak_ptr<EventQueue> events{};
  std::shared_ptr<DeferredReplyState> state{};

  void abort_if_created() noexcept {
    if (state) {
      state->abort();
    }
  }
};

// The model-visible error result for a call that produced no usable handler
// value: a refusal, a failed handler, invalid handler JSON, or an unknown tool.
// Falls back to a fixed text and then to a framework failure when the message
// itself will not fit.
[[nodiscard]] Result<ToolResultBlock> error_result(const ToolCallBlock& call,
                                                   std::string_view message,
                                                   std::size_t max_result_bytes);

// Model-visible error result when no registration matches `call.name`.
[[nodiscard]] Result<ToolResultBlock> unknown_tool_result(const ToolSnapshot& snapshot,
                                                          const ToolCallBlock& call,
                                                          std::size_t max_result_bytes);

// Host-side Error recorded when a tool handler throws a std::exception.
[[nodiscard]] Error handler_exception(const std::exception& thrown);

// Validates and lowers a deferred tool outcome on the host thread, matching
// synchronous tool settlement semantics.
[[nodiscard]] Result<ToolResultBlock>
settle_deferred_outcome(const ToolCallBlock& call, DeferredOutcome outcome,
                        std::size_t max_result_bytes,
                        std::optional<Error>* handler_error = nullptr);

// Invokes one already-resolved synchronous handler.
[[nodiscard]] Result<ToolResultBlock>
dispatch_tool_handler(DispatchedToolHandler& handler, const ToolCallBlock& call,
                      const ToolCallContext& context, std::size_t max_result_bytes,
                      std::optional<Error>* handler_error = nullptr);

// Runs the call's synchronous handler. When the handler returns an error or throws a
// std::exception and `handler_error` is not null, the error is also kept there for
// the host.
[[nodiscard]] Result<ToolResultBlock>
dispatch_tool(const ToolSnapshot& snapshot, const ToolCallBlock& call,
              const ToolCallContext& context, std::size_t max_result_bytes,
              std::optional<Error>* handler_error = nullptr);

} // namespace harnesscpp::detail
