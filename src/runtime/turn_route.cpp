#include "runtime/pump.hpp"
#include "runtime/tool_dispatch.hpp"

#include <algorithm>
#include <cassert>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace scry::detail {
namespace {

template <typename> inline constexpr bool unhandled_worker_event = false;

// The context borrows from the event, which outlives the dispatch that uses it.
[[nodiscard]] ToolCallContext call_context(const TurnId turn_id,
                                           const ToolCallEvent& event) noexcept {
  return {
      .turn_id = turn_id,
      .call_id = event.call.id,
      .tool_name = event.call.name,
      .round = event.round,
      .index = event.index,
  };
}

// Model-visible refusal text for a call the per-turn limit will not admit. It
// tells the model what to do next rather than only what went wrong, because it
// is the model that has to get the turn moving again.
constexpr std::string_view call_limit_message =
    "tool call limit for this turn reached; respond without calling tools";

// The same refusal in a typed turn. The request still requires a tool call and
// the turn can only end on its response tool, so answering without tools would
// fail the turn; the model is told to finish on that tool instead.
[[nodiscard]] std::string
typed_call_limit_message(const std::string_view response_tool) {
  std::string message{"tool call limit for this turn reached; call "};
  message.append(response_tool);
  message.append(" on its own with your final answer, and call no other tool");
  return message;
}

// An admission hook that throws is treated exactly like a handler that throws:
// the call is refused with the same fixed text, and the exception text stays on
// the host side of the boundary.
[[nodiscard]] std::optional<ToolRejection>
consult_admission(ToolAdmissionCallback& hook, const ToolRequest& request) noexcept {
  try {
    return hook(request);
  } catch (...) {
    return ToolRejection{.model_message = std::string{handler_failed_message}};
  }
}

// Marks a route as running a callback, and on the way out performs the clear
// that a disconnect made from inside that callback had to defer. It is a guard
// rather than a statement after the call because a host callback may throw, and
// the Harness has to stay valid on that path too.
class InvocationGuard final {
public:
  InvocationGuard(bool& invoking, const bool& disconnected,
                  TurnCallbacks& callbacks) noexcept
      : invoking_(invoking), disconnected_(disconnected), callbacks_(callbacks) {
    invoking_ = true;
  }
  InvocationGuard(const InvocationGuard&) = delete;
  InvocationGuard(InvocationGuard&&) = delete;
  InvocationGuard& operator=(const InvocationGuard&) = delete;
  InvocationGuard& operator=(InvocationGuard&&) = delete;
  ~InvocationGuard() {
    invoking_ = false;
    if (disconnected_) {
      callbacks_ = TurnCallbacks{};
    }
  }

private:
  bool& invoking_;
  const bool& disconnected_;
  TurnCallbacks& callbacks_;
};

} // namespace

TurnRoute::TurnRoute(const TurnId turn_id, std::shared_ptr<std::atomic<bool>> cancelled,
                     std::weak_ptr<CommandQueue> commands,
                     std::shared_ptr<ConversationState> conversation,
                     TurnRouteOptions options)
    : turn_id_(turn_id), cancelled_(std::move(cancelled)),
      commands_(std::move(commands)), conversation_(std::move(conversation)),
      tools_(std::move(options.tools)),
      max_tool_result_bytes_(options.max_tool_result_bytes),
      max_conversation_bytes_(options.max_conversation_bytes),
      max_tool_calls_(options.max_tool_calls), callbacks_(std::move(options.callbacks)),
      validate_answer_(std::move(options.validate_answer)),
      response_tool_name_(std::move(options.response_tool_name)) {}

TurnId TurnRoute::id() const noexcept { return turn_id_; }

bool TurnRoute::cancel() noexcept {
  if (terminal_) {
    return false;
  }
  const auto changed = !cancelled_->exchange(true, std::memory_order_relaxed);
  if (changed) {
    if (const auto commands = commands_.lock()) {
      commands->push(CancelTurnCommand{.turn_id = turn_id_});
    }
  }
  return changed;
}

// Dropping the callbacks is the whole operation: the pump then releases text
// and terminal events instead of delivering them, while tool dispatch and the
// history commit, which belong to the registry and the Conversation, carry on.
// A host may call this from inside a callback the route is running, and the
// callbacks own that closure, so dropping them there would free the running
// frame's own captures; InvocationGuard drops them once the call returns.
bool TurnRoute::disconnect() noexcept {
  if (disconnected_ || finished()) {
    return false;
  }
  disconnected_ = true;
  if (!invoking_) {
    callbacks_ = TurnCallbacks{};
  }
  return true;
}

void TurnRoute::detach() noexcept { attached_ = false; }

bool TurnRoute::terminal() const noexcept { return terminal_; }

// A turn is finished once its terminal outcome reached the host, or once it
// would have when no on_finished was supplied.
bool TurnRoute::finished() const noexcept {
  return terminal_ && (!callbacks_.on_finished || terminal_delivered_);
}

// A finished turn never dispatches another tool or reports another outcome, so
// once nothing is pending for it the host closures and the frozen tool snapshot
// are dead weight. Everything the handle still answers for - identity, cancel
// flag, terminal and finished state - is left untouched, and retiring twice is
// harmless because finished() stays true once the callbacks are gone.
void TurnRoute::retire() noexcept {
  callbacks_ = TurnCallbacks{};
  validate_answer_ = AnswerValidator{};
  tools_.reset();
}

bool TurnRoute::has_callback(const WorkerEvent& event) const noexcept {
  return std::visit(
      [this](const auto& value) {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, TextDeltaEvent>) {
          return static_cast<bool>(callbacks_.on_text_delta);
        } else if constexpr (std::is_same_v<Event, ToolCallEvent>) {
          // A tool call is acted on by the route itself rather than observed, so
          // one it can no longer dispatch is dead rather than pending.
          return !terminal_ && !tool_dispatch_failed_;
        } else if constexpr (std::is_same_v<Event, CompletionEvent> ||
                             std::is_same_v<Event, ErrorEvent> ||
                             std::is_same_v<Event, CancelledEvent>) {
          return static_cast<bool>(callbacks_.on_finished);
        } else {
          static_assert(unhandled_worker_event<Event>,
                        "TurnRoute::has_callback must classify every WorkerEvent");
        }
      },
      event);
}

void TurnRoute::invoke(WorkerEvent& event) {
  const InvocationGuard guard{invoking_, disconnected_, callbacks_};
  std::visit(
      [this](auto& value) {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, TextDeltaEvent>) {
          callbacks_.on_text_delta(value.text);
        } else if constexpr (std::is_same_v<Event, ToolCallEvent>) {
          dispatch(value);
        } else if constexpr (std::is_same_v<Event, CompletionEvent>) {
          // commit_completion captured the text before moving the transcript
          // into the Conversation. The event is consumed by this delivery, so
          // every payload it still owns moves into the Completion.
          terminal_delivered_ = true;
          callbacks_.on_finished(Completion{
              .turn_id = value.turn_id,
              .text = std::move(value.text),
              .finish_reason = value.finish_reason,
              .usage = value.usage,
              .attempt_count = value.attempt_count,
              .provider_request_id = std::move(value.provider_request_id),
              .tool_round_count = value.tool_round_count,
              .tool_call_count = value.tool_call_count,
              .rejected_tool_call_count = rejected_count_,
              .unexecuted_tool_calls = std::move(value.unexecuted_tool_calls),
              .structured = std::move(value.structured),
              .answer_attempt_count = value.answer_attempt_count,
          });
        } else if constexpr (std::is_same_v<Event, ErrorEvent>) {
          terminal_delivered_ = true;
          callbacks_.on_finished(std::unexpected(std::move(value.error)));
        } else if constexpr (std::is_same_v<Event, CancelledEvent>) {
          terminal_delivered_ = true;
          callbacks_.on_finished(std::unexpected(Error{
              .category = ErrorCategory::cancelled,
              .message = "turn cancelled",
              .turn_id = value.turn_id,
          }));
        } else {
          static_assert(unhandled_worker_event<Event>,
                        "TurnRoute::invoke must handle every WorkerEvent");
        }
      },
      event);
}

// The two gates in front of a handler: the per-turn limit, then the host's
// admission hook. An engaged value is the refusal the model is given in place of
// a result. Every call that reaches the route counts against the limit,
// including one naming a tool nobody registered: the model spent the turn's
// budget by asking. An unknown tool is refused by dispatch_tool with its own
// text and the hook is not consulted, because there is no handler to admit.
std::optional<Result<ToolResultBlock>> TurnRoute::admit(const ToolCallEvent& event) {
  ++dispatched_count_;
  if (max_tool_calls_ && dispatched_count_ > *max_tool_calls_) {
    ++rejected_count_;
    if (!response_tool_name_.empty()) {
      return error_result(event.call, typed_call_limit_message(response_tool_name_),
                          max_tool_result_bytes_);
    }
    return error_result(event.call, call_limit_message, max_tool_result_bytes_);
  }
  if (callbacks_.on_tool_request && find_tool(*tools_, event.call.name) != nullptr) {
    const auto rejection =
        consult_admission(callbacks_.on_tool_request,
                          ToolRequest{.context = call_context(turn_id_, event),
                                      .arguments = event.call.arguments});
    if (rejection) {
      ++rejected_count_;
      return error_result(event.call, rejection->model_message, max_tool_result_bytes_);
    }
  }
  return std::nullopt;
}

// What the model is told about one call, or nothing when the turn was cancelled
// before the handler ran. A hook may cancel the turn and still admit the call.
// Cancellation is honored before the handler runs, because a handler's side
// effects on host state are the one thing the rollback cannot undo; the limit and
// the hook have already spent their counts by then, and a suppressed call is not
// a refusal.
std::optional<Result<ToolResultBlock>>
TurnRoute::produce(const ToolCallEvent& event, std::optional<Error>& handler_error) {
  auto refusal = admit(event);
  if (cancelled_->load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  if (refusal) {
    return refusal;
  }
  return dispatch_tool(*tools_, event.call, call_context(turn_id_, event),
                       max_tool_result_bytes_, &handler_error);
}

// Takes the consumed event by mutable reference so that, once the result is
// posted, the call's own strings move into the observation.
void TurnRoute::dispatch(ToolCallEvent& event) {
  // has_callback() refuses tool events once the route retired its snapshot.
  assert(tools_ != nullptr);
  if (cancelled_->load(std::memory_order_acquire)) {
    return;
  }
  remaining_exchange_bytes_ =
      std::min(remaining_exchange_bytes_, event.remaining_exchange_bytes);
  if (event.role != ToolCallRole::tool) {
    settle_answer(event);
    return;
  }
  std::optional<Error> handler_error{};
  auto produced = produce(event, handler_error);
  if (!produced) {
    return;
  }
  auto result = std::move(*produced);
  charge_result(result);
  if (cancelled_->load(std::memory_order_acquire)) {
    return;
  }
  auto observed = observation(event, result, std::move(handler_error));
  post(ToolResultCommand{
      .turn_id = turn_id_,
      .result = std::move(result),
  });
  if (observed) {
    // Runs after the result is posted: call_context() and ToolRequest borrow
    // event.call's strings only inside produce(), so they are free to move.
    observed->id = std::move(event.call.id);
    observed->name = std::move(event.call.name);
    observed->arguments = std::move(event.call.arguments);
    callbacks_.on_tool_call(*observed);
  }
}

// A response-tool call is Scry's own business, not the host's: it reaches no
// handler, no per-turn call limit, no on_tool_request, and no on_tool_call, and
// it is not counted as a host tool call. Only the validator of a lone candidate
// runs host code, under the same invocation guard and cancellation rules as a
// handler.
void TurnRoute::settle_answer(ToolCallEvent& event) {
  auto rejection =
      event.role == ToolCallRole::answer
          ? check_answer(event.call)
          : std::optional{error_result(
                event.call,
                "call " + event.call.name +
                    " exactly once, on its own, after your other tool calls have "
                    "returned",
                max_tool_result_bytes_)};
  if (cancelled_->load(std::memory_order_acquire)) {
    return;
  }
  if (!rejection) {
    post(AnswerAcceptedCommand{.turn_id = turn_id_,
                               .call_id = std::move(event.call.id)});
    return;
  }
  charge_result(*rejection);
  post(ToolResultCommand{.turn_id = turn_id_, .result = std::move(*rejection)});
}

// The validator is treated as a handler is: its published model_message is what
// the model reads, and an error without one, or a throw, gives the model the same
// fixed text a failing handler does.
std::optional<Result<ToolResultBlock>>
TurnRoute::check_answer(const ToolCallBlock& call) {
  if (!validate_answer_) {
    return std::nullopt;
  }
  Status verdict{};
  try {
    verdict = validate_answer_(call.arguments);
  } catch (...) {
    return error_result(call, handler_failed_message, max_tool_result_bytes_);
  }
  if (verdict) {
    return std::nullopt;
  }
  const auto& published = verdict.error().model_message;
  return error_result(
      call, published.empty() ? handler_failed_message : std::string_view{published},
      max_tool_result_bytes_);
}

void TurnRoute::charge_result(Result<ToolResultBlock>& result) {
  if (result) {
    const auto result_bytes = content_payload_bytes(*result);
    if (result_bytes > remaining_exchange_bytes_) {
      result = std::unexpected(Error{
          .category = ErrorCategory::resource_limit,
          .message = "tool results exceed the remaining Conversation byte limit",
      });
    } else {
      remaining_exchange_bytes_ -= result_bytes;
    }
  }
  if (!result) {
    tool_dispatch_failed_ = true;
  }
}

void TurnRoute::post(WorkerCommand command) {
  if (const auto commands = commands_.lock()) {
    commands->push(std::move(command));
  }
}

// The observer sees the same result the model receives. It is built before the
// result is posted, because the command queue takes the result block. A framework
// failure fails the turn instead, and the observer does not fire. A handler or
// hook that disconnected inside this dispatch is checked explicitly, because
// InvocationGuard defers clearing on_tool_call until the frame returns.
std::optional<ToolCall>
TurnRoute::observation(const ToolCallEvent& event,
                       const Result<ToolResultBlock>& result,
                       std::optional<Error> handler_error) const {
  if (!result.has_value() || !callbacks_.on_tool_call || disconnected_) {
    return std::nullopt;
  }
  return ToolCall{
      .turn_id = turn_id_,
      .result = result->result,
      .is_error = result->is_error,
      .error = std::move(handler_error),
      .round = event.round,
      .index = event.index,
  };
}

} // namespace scry::detail
