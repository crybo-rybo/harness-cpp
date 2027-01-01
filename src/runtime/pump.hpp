#pragma once

#include "runtime/config.hpp"
#include "runtime/queue.hpp"
#include "runtime/state.hpp"
#include "runtime/tool_registry_impl.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <harnesscpp/events.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <utility>

namespace harnesscpp::detail {

template <typename Fn> class ScopeGuard final {
public:
  explicit ScopeGuard(Fn fn) noexcept : fn_(std::move(fn)) {}
  ~ScopeGuard() { fn_(); }

  ScopeGuard(const ScopeGuard&) = delete;
  ScopeGuard& operator=(const ScopeGuard&) = delete;

private:
  Fn fn_;
};

struct TurnRouteOptions {
  FrozenToolEntries tools{};
  std::size_t max_tool_result_bytes{};
  std::size_t max_conversation_bytes{std::numeric_limits<std::size_t>::max()};
  // Per-turn streamed-event ceiling for queued deferred tool errors.
  std::size_t max_deferred_error_bytes{terminal_event_reserve};
  std::optional<std::uint32_t> max_tool_calls{};
  TurnCallbacks callbacks{};
  // A typed turn's answer check. It is not a callback: disconnecting leaves it in
  // place, as it leaves tool handlers, so the turn can still complete.
  AnswerValidator validate_answer{};
  // Host event queue, used by deferred tools to deliver off-thread resolutions.
  std::weak_ptr<EventQueue> events{};
};

class TurnRoute final {
public:
  TurnRoute(TurnId turn_id, std::weak_ptr<CommandQueue> commands,
            std::shared_ptr<ConversationState> conversation, TurnRouteOptions options);

  [[nodiscard]] TurnId id() const noexcept;
  [[nodiscard]] bool cancel() noexcept;
  [[nodiscard]] bool disconnect() noexcept;

  void detach() noexcept;
  [[nodiscard]] bool disconnected() const noexcept;
  [[nodiscard]] bool terminal() const noexcept;
  [[nodiscard]] bool finished() const noexcept;
  void retire() noexcept;
  void stop_deferred() noexcept;

  [[nodiscard]] bool has_callback(const WorkerEvent& event) const noexcept;
  // Takes the event by mutable reference so the payloads it owns move into the
  // callback's value instead of being copied into it.
  void invoke(WorkerEvent& event);

private:
  // PumpState owns the route's delivery bookkeeping: the terminal and attached
  // flags, the pending-entry count, and the Conversation the commit writes to.
  friend class PumpState;

  [[nodiscard]] std::optional<Result<ToolResultBlock>>
  admit(const ToolCallEvent& event);
  void dispatch(ToolCallEvent& event);
  void dispatch_deferred(DispatchedDeferredHandler& handler, ToolCallEvent& event,
                         const ToolCallContext& context);
  void settle_deferred(DeferredToolResultEvent& event);
  void finish_tool_call(ToolCallBlock& call, std::uint32_t round, std::uint32_t index,
                        Result<ToolResultBlock> result,
                        std::optional<Error> handler_error);
  // Runs the validator on a candidate answer and posts its verdict.
  void settle_answer(const AnswerEvent& event);
  // Empty when the answer is accepted; otherwise what the model is told.
  [[nodiscard]] std::optional<std::string> check_answer(const schemacpp::Json& answer);
  // Charges a result against the exchange budget; a failure marks dispatch failed.
  void charge_result(Result<ToolResultBlock>& result);
  void sync_deferred_budget() const noexcept;
  void post(WorkerCommand command);
  [[nodiscard]] std::optional<ToolCall>
  observation(std::uint32_t round, std::uint32_t index,
              const Result<ToolResultBlock>& result,
              std::optional<Error> handler_error) const;

  TurnId turn_id_{};
  std::weak_ptr<CommandQueue> commands_{};
  std::weak_ptr<EventQueue> events_{};
  std::shared_ptr<ConversationState> conversation_{};
  FrozenToolEntries tools_{};
  // Lazily initialized only if a deferred tool actually runs on this turn, so
  // ordinary turns incur zero stop_source or atomic-budget allocation overhead.
  std::stop_source cancel_source_{std::nostopstate};
  std::shared_ptr<std::atomic<std::size_t>> deferred_budget_{};
  std::size_t max_tool_result_bytes_{};
  std::size_t remaining_exchange_bytes_{std::numeric_limits<std::size_t>::max()};
  [[maybe_unused]] std::size_t max_conversation_bytes_{};
  std::size_t max_deferred_error_bytes_{};
  // One per entry the pump retains for this route, released as it drops each.
  std::size_t pending_events_{};
  std::optional<std::uint32_t> max_tool_calls_{};
  // Calls this route has taken charge of, and the subset it refused. Both are
  // route-owned: the machine counts what the model asked for, not what ran.
  std::uint32_t dispatched_count_{};
  std::uint32_t rejected_count_{};
  bool attached_{true};
  bool cancelled_{false};
  bool disconnected_{false};
  bool invoking_{false};
  bool terminal_{false};
  bool terminal_delivered_{false};
  bool tool_dispatch_failed_{false};
  TurnCallbacks callbacks_{};
  AnswerValidator validate_answer_{};
};

using PumpClock = std::move_only_function<std::chrono::steady_clock::time_point()>;

class PumpState final {
public:
  explicit PumpState(std::shared_ptr<EventQueue> events, PumpClock clock = {});

  void add_route(std::shared_ptr<TurnRoute> route);
  // The pointer stays valid until the next clean_routes(), which runs only at
  // the end of update(). update() is non-reentrant and nothing a host callback
  // can call - disconnect(), cancel(), send() - erases a route, so a lookup made
  // before running a callback still names a live route after it.
  [[nodiscard]] TurnRoute* find_route(TurnId turn_id) const noexcept;
  [[nodiscard]] std::size_t live_route_count() const noexcept;
  [[nodiscard]] bool updating() const noexcept;

  [[nodiscard]] UpdateStats update(UpdateOptions options);
  // Signals stop on all pending deferred tool replies and rejects further deferred
  // pushes before the worker joins during Harness teardown.
  void cancel_deferred() noexcept;
  void shutdown() noexcept;

private:
  struct PendingCallback {
    WorkerEvent event{};
    std::size_t accounted_bytes{};
    bool deferred_value{false};
  };

  [[nodiscard]] bool ingest_events(std::chrono::steady_clock::time_point deadline);
  void accept_event(WorkerEvent event);
  [[nodiscard]] bool coalesce_pending_delta(const TextDeltaEvent& event,
                                            std::size_t accounted_bytes);
  void apply_terminal(TurnRoute& route, WorkerEvent& event);
  [[nodiscard]] bool deliver_one(std::size_t& callbacks_delivered);
  [[nodiscard]] bool has_deliverable() const noexcept;
  void release_entry(TurnRoute* route, const PendingCallback& entry);
  void release_discarded();
  void clean_routes();

  std::shared_ptr<EventQueue> events_{};
  PumpClock clock_{};
  std::unordered_map<TurnId, std::shared_ptr<TurnRoute>, TurnIdHash> routes_{};
  std::deque<PendingCallback> pending_callbacks_{};
  bool updating_{false};
};

} // namespace harnesscpp::detail
