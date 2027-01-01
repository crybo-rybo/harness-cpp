#include "runtime/pump.hpp"
#include "runtime/tool_dispatch.hpp"

#include <algorithm>
#include <cassert>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace harnesscpp::detail {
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

constexpr std::string_view validation_failed_message = "the answer failed validation";

void cap_utf8(std::string& text, const std::size_t limit) noexcept {
  if (text.size() <= limit) {
    return;
  }
  auto end = limit;
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
    --end;
  }
  text.resize(end);
}

// An admission hook that throws is treated exactly like a handler that throws:
// the call is refused with the same fixed text, and the exception text stays on
// the host side of the boundary.
[[nodiscard]] std::optional<ToolRejection>
consult_admission(ToolAdmissionCallback& hook, const ToolRequest& request) noexcept {
  return invoke_host_callable([&] { return hook(request); })
      .value_or(std::optional{
          ToolRejection{.model_message = std::string{handler_failed_message}}});
}

} // namespace

TurnRoute::TurnRoute(const TurnId turn_id, std::weak_ptr<CommandQueue> commands,
                     std::shared_ptr<ConversationState> conversation,
                     TurnRouteOptions options)
    : turn_id_(turn_id), commands_(std::move(commands)),
      events_(std::move(options.events)), conversation_(std::move(conversation)),
      tools_(std::move(options.tools)),
      max_tool_result_bytes_(options.max_tool_result_bytes),
      max_conversation_bytes_(options.max_conversation_bytes),
      max_deferred_error_bytes_(options.max_deferred_error_bytes),
      max_tool_calls_(options.max_tool_calls), callbacks_(std::move(options.callbacks)),
      validate_answer_(std::move(options.validate_answer)) {}

TurnId TurnRoute::id() const noexcept { return turn_id_; }

void TurnRoute::stop_deferred() noexcept {
  if (cancel_source_.stop_possible()) {
    cancel_source_.request_stop();
  }
}

bool TurnRoute::cancel() noexcept {
  if (terminal_ || cancelled_) {
    return false;
  }
  cancelled_ = true;
  post(CancelTurnCommand{.turn_id = turn_id_});
  stop_deferred();
  return true;
}

// Dropping the callbacks is the whole operation: the pump then releases text
// and terminal events instead of delivering them, while tool dispatch and the
// history commit, which belong to the registry and the Conversation, carry on.
// A host may call this from inside a callback the route is running, and the
// callbacks own that closure, so dropping them there would free the running
// frame's own captures. The scope guard drops them on return.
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

bool TurnRoute::disconnected() const noexcept { return disconnected_; }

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
  stop_deferred();
  callbacks_ = TurnCallbacks{};
  validate_answer_ = AnswerValidator{};
  tools_.reset();
  deferred_budget_.reset();
}

bool TurnRoute::has_callback(const WorkerEvent& event) const noexcept {
  return std::visit(
      [this](const auto& value) {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, TextDeltaEvent>) {
          return static_cast<bool>(callbacks_.on_text_delta);
        } else if constexpr (std::is_same_v<Event, ToolCallEvent> ||
                             std::is_same_v<Event, DeferredToolResultEvent> ||
                             std::is_same_v<Event, AnswerEvent>) {
          // A tool call, deferred result, or answer is acted on by the route itself
          // rather than observed, so one it can no longer act on is dead.
          return !terminal_ && !cancelled_ && !tool_dispatch_failed_;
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
  invoking_ = true;
  // Marks the route as running a callback, and on the way out clears callbacks
  // if disconnect() was deferred from inside one (including when it throws).
  const ScopeGuard guard{[this]() noexcept {
    invoking_ = false;
    if (disconnected_) {
      callbacks_ = TurnCallbacks{};
    }
  }};
  std::visit(
      [this](auto& value) {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, TextDeltaEvent>) {
          callbacks_.on_text_delta(value.text);
        } else if constexpr (std::is_same_v<Event, ToolCallEvent>) {
          dispatch(value);
        } else if constexpr (std::is_same_v<Event, DeferredToolResultEvent>) {
          settle_deferred(value);
        } else if constexpr (std::is_same_v<Event, AnswerEvent>) {
          settle_answer(value);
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
// budget by asking. An unknown tool is refused by unknown_tool_result with its own
// text, and unusable arguments in dispatch(). The hook is not consulted for either,
// because no handler could run.
std::optional<Result<ToolResultBlock>> TurnRoute::admit(const ToolCallEvent& event) {
  ++dispatched_count_;
  if (max_tool_calls_ && dispatched_count_ > *max_tool_calls_) {
    ++rejected_count_;
    return error_result(event.call, call_limit_message, max_tool_result_bytes_);
  }
  if (callbacks_.on_tool_request && !event.argument_error &&
      find_tool(*tools_, event.call.name) != nullptr) {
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

// Takes the consumed event by mutable reference so that, once the result is
// posted, the call's own strings move into the observation (or into a pending
// deferred reply state without copying).
void TurnRoute::dispatch(ToolCallEvent& event) {
  // has_callback() refuses tool events once the route retired its snapshot.
  assert(tools_ != nullptr);
  if (cancelled_) {
    return;
  }
  remaining_exchange_bytes_ =
      std::min(remaining_exchange_bytes_, event.remaining_exchange_bytes);
  sync_deferred_budget();

  auto refusal = admit(event);
  if (cancelled_) {
    return;
  }
  if (refusal) {
    finish_tool_call(event.call, event.round, event.index, std::move(*refusal),
                     std::nullopt);
    return;
  }

  const auto* const registration = find_tool(*tools_, event.call.name);
  if (registration == nullptr) {
    finish_tool_call(event.call, event.round, event.index,
                     unknown_tool_result(*tools_, event.call, max_tool_result_bytes_),
                     std::nullopt);
    return;
  }
  if (event.argument_error) {
    auto error = std::move(event.argument_error);
    auto result =
        error_result(event.call, error->model_message, max_tool_result_bytes_);
    finish_tool_call(event.call, event.round, event.index, std::move(result),
                     std::move(error));
    return;
  }

  const auto context = call_context(turn_id_, event);
  if (registration->deferred_handler) {
    dispatch_deferred(registration->deferred_handler, event, context);
    return;
  }
  std::optional<Error> handler_error{};
  auto result = dispatch_tool_handler(registration->handler, event.call, context,
                                      max_tool_result_bytes_, &handler_error);
  finish_tool_call(event.call, event.round, event.index, std::move(result),
                   std::move(handler_error));
}

void TurnRoute::dispatch_deferred(DispatchedDeferredHandler& handler,
                                  ToolCallEvent& event,
                                  const ToolCallContext& context) {
  DeferredReplySession session{
      .turn_id = turn_id_,
      .round = event.round,
      .index = event.index,
      .max_tool_result_bytes = max_tool_result_bytes_,
      .max_deferred_error_bytes = max_deferred_error_bytes_,
      .remaining_exchange_bytes = remaining_exchange_bytes_,
      .deferred_budget = &deferred_budget_,
      .cancel_source = &cancel_source_,
      .events = events_,
  };
  DeferredReplySource source{&session};

  std::optional<Error> decode_error{};
  std::optional<Error> caught_exception{};
  bool caught_unknown = false;
  try {
    decode_error = handler(context, event.call.arguments, source);
  } catch (const std::exception& thrown) {
    caught_exception = handler_exception(thrown);
  } catch (...) {
    caught_unknown = true;
  }

  if (cancelled_) {
    session.abort_if_created();
    return;
  }
  if (decode_error) {
    session.abort_if_created();
    std::optional<Error> handler_error{};
    auto result =
        settle_deferred_outcome(event.call,
                                DeferredOutcome{.kind = DeferredOutcomeKind::tool_error,
                                                .error = std::move(*decode_error)},
                                max_tool_result_bytes_, &handler_error);
    finish_tool_call(event.call, event.round, event.index, std::move(result),
                     std::move(handler_error));
    return;
  }
  if (!session.state) {
    // An exception escaped before a reply handle was constructed (for example from a
    // reflected argument validator).
    auto outcome =
        caught_exception
            ? DeferredOutcome{.kind = DeferredOutcomeKind::tool_error,
                              .error = std::move(*caught_exception)}
            : DeferredOutcome{.kind = DeferredOutcomeKind::unknown_exception};
    std::optional<Error> handler_error{};
    auto result = settle_deferred_outcome(event.call, std::move(outcome),
                                          max_tool_result_bytes_, &handler_error);
    finish_tool_call(event.call, event.round, event.index, std::move(result),
                     std::move(handler_error));
    return;
  }

  auto inline_outcome = session.state->finish_handler(
      event.call, std::move(caught_exception), caught_unknown);
  if (!inline_outcome) {
    return;
  }
  std::optional<Error> handler_error{};
  auto result = settle_deferred_outcome(event.call, std::move(*inline_outcome),
                                        max_tool_result_bytes_, &handler_error);
  finish_tool_call(event.call, event.round, event.index, std::move(result),
                   std::move(handler_error));
}

void TurnRoute::settle_deferred(DeferredToolResultEvent& event) {
  if (cancelled_ || tool_dispatch_failed_) {
    return;
  }
  std::optional<Error> handler_error{};
  auto result = settle_deferred_outcome(event.call, std::move(event.outcome),
                                        max_tool_result_bytes_, &handler_error);
  finish_tool_call(event.call, event.round, event.index, std::move(result),
                   std::move(handler_error));
}

void TurnRoute::finish_tool_call(ToolCallBlock& call, const std::uint32_t round,
                                 const std::uint32_t index,
                                 Result<ToolResultBlock> result,
                                 std::optional<Error> handler_error) {
  charge_result(result);
  if (cancelled_) {
    return;
  }
  const bool failed = !result;
  auto observed = observation(round, index, result, std::move(handler_error));
  post(ToolResultCommand{
      .turn_id = turn_id_,
      .result = std::move(result),
  });
  if (failed) {
    stop_deferred();
    return;
  }
  if (observed) {
    // Runs after the result is posted: call_context() and ToolRequest borrow
    // call's strings only before settlement, so they are free to move.
    observed->id = std::move(call.id);
    observed->name = std::move(call.name);
    observed->arguments = std::move(call.arguments);
    callbacks_.on_tool_call(*observed);
  }
}

// The validator runs under the same invocation guard and cancellation rules as a tool
// handler. It is no tool: the per-turn call limit and the tool hooks do not see it.
void TurnRoute::settle_answer(const AnswerEvent& event) {
  if (cancelled_) {
    return;
  }
  auto rejection = check_answer(event.answer);
  if (cancelled_) {
    return;
  }
  post(AnswerVerdictCommand{.turn_id = turn_id_, .rejection = std::move(rejection)});
}

// Only text the validator published for the model travels on. One that throws, or
// publishes nothing usable, gives the model a fixed text.
std::optional<std::string> TurnRoute::check_answer(const schemacpp::Json& answer) {
  if (!validate_answer_) {
    return std::nullopt;
  }
  auto verdict = invoke_host_callable([&] { return validate_answer_(answer); });
  if (verdict && *verdict) {
    return std::nullopt;
  }
  auto reason = verdict ? std::move(verdict->error().model_message) : std::string{};
  if (reason.empty() || !schemacpp::is_valid_utf8(reason)) {
    reason = std::string{validation_failed_message};
  }
  cap_utf8(reason, max_tool_result_bytes_);
  if (reason.empty()) {
    reason = std::string{validation_failed_message};
    cap_utf8(reason, max_tool_result_bytes_);
  }
  return reason;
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
      sync_deferred_budget();
    }
  }
  if (!result) {
    tool_dispatch_failed_ = true;
  }
}

void TurnRoute::sync_deferred_budget() const noexcept {
  if (deferred_budget_) {
    deferred_budget_->store(remaining_exchange_bytes_, std::memory_order_relaxed);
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
// the scope guard defers clearing on_tool_call until the frame returns.
std::optional<ToolCall>
TurnRoute::observation(const std::uint32_t round, const std::uint32_t index,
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
      .round = round,
      .index = index,
  };
}

} // namespace harnesscpp::detail
