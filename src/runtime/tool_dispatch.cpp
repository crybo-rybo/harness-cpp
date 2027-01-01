#include "runtime/tool_dispatch.hpp"

#include "kernel/error.hpp"
#include "kernel/json_text.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <exception>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

// Conversation::to_json() embeds each tool result five levels down
// (document -> messages -> message -> content -> block -> result). Keeping
// handler results within this bound guarantees committed history can be saved.
constexpr std::size_t max_tool_result_depth = schemacpp::max_json_depth - 5;

[[nodiscard]] Error oversized_result() {
  return make_error(ErrorCategory::resource_limit,
                    "tool result exceeds the configured byte limit");
}

[[nodiscard]] Result<ToolResultBlock>
successful_result(const ToolCallBlock& call, const schemacpp::Json& value,
                  const std::size_t max_result_bytes) {
  // Canonicalizing parses and re-serializes, so rejecting an already-oversized
  // payload here keeps an unbounded handler return from being parsed at all.
  if (value.text.size() > max_result_bytes) {
    return std::unexpected(oversized_result());
  }
  auto parsed = schemacpp::JsonView::parse(value.text);
  if (!parsed) {
    // Keep host JSON and parser diagnostics out of the model's reply.
    return error_result(call, "tool handler returned invalid JSON", max_result_bytes);
  }
  if (parsed->depth() > max_tool_result_depth) {
    return error_result(call, "tool handler returned JSON nested too deeply",
                        max_result_bytes);
  }
  auto canonical = parsed->to_json();
  if (canonical.text.size() > max_result_bytes) {
    return std::unexpected(oversized_result());
  }
  return ToolResultBlock{
      .tool_call_id = call.id,
      .result = std::move(canonical),
  };
}

// The model already received every registered name in the request's tool list, so
// naming them back is a reminder rather than a disclosure. They are sorted, so the
// text does not depend on the order of registration.
[[nodiscard]] std::string unknown_tool_message(const ToolSnapshot& snapshot,
                                               const std::string_view requested) {
  std::vector<std::string_view> names;
  names.reserve(snapshot.size());
  for (const auto& registration : snapshot) {
    names.emplace_back(registration->definition.name);
  }
  std::ranges::sort(names);
  return schemacpp::unknown_tool_error(requested, names).model_message;
}

} // namespace

DeferredReplyState::DeferredReplyState(
    const TurnId turn_id, const std::uint32_t round, const std::uint32_t index,
    const std::size_t max_tool_result_bytes, const std::size_t max_deferred_error_bytes,
    std::shared_ptr<std::atomic<std::size_t>> remaining_exchange_bytes,
    std::stop_token cancel_token, std::weak_ptr<EventQueue> events) noexcept
    : turn_id_(turn_id), round_(round), index_(index),
      max_tool_result_bytes_(max_tool_result_bytes),
      max_deferred_error_bytes_(max_deferred_error_bytes),
      remaining_exchange_bytes_(std::move(remaining_exchange_bytes)),
      cancel_token_(std::move(cancel_token)), events_(std::move(events)) {}

bool DeferredReplyState::active() const noexcept {
  if (cancel_token_.stop_requested()) {
    return false;
  }
  const std::scoped_lock lock{mutex_};
  return !resolved_ && (in_handler_ || !events_.expired());
}

bool DeferredReplyState::cancelled() const noexcept {
  return cancel_token_.stop_requested();
}

std::stop_token DeferredReplyState::stop_token() const noexcept {
  return cancel_token_;
}

bool DeferredReplyState::resolve_json(schemacpp::Json value) {
  if (value.text.size() > max_tool_result_bytes_) {
    return resolve_outcome(DeferredOutcome{.kind = DeferredOutcomeKind::oversized});
  }
  return resolve_outcome(DeferredOutcome{
      .kind = DeferredOutcomeKind::value,
      .value = std::move(value),
  });
}

bool DeferredReplyState::resolve_error(Error error) {
  return resolve_outcome(DeferredOutcome{
      .kind = DeferredOutcomeKind::tool_error,
      .error = std::move(error),
  });
}

bool DeferredReplyState::resolve_unknown_exception() {
  return resolve_outcome(
      DeferredOutcome{.kind = DeferredOutcomeKind::unknown_exception});
}

bool DeferredReplyState::resolve_outcome(DeferredOutcome outcome) {
  if (cancel_token_.stop_requested()) {
    return false;
  }
  std::shared_ptr<EventQueue> queue;
  DeferredToolResultEvent event;
  {
    const std::scoped_lock lock{mutex_};
    if (resolved_ || cancel_token_.stop_requested()) {
      return false;
    }
    if (in_handler_) {
      resolved_ = true;
      inline_outcome_ = std::move(outcome);
      events_.reset();
      return true;
    }
    queue = events_.lock();
    if (!queue) {
      resolved_ = true;
      events_.reset();
      return false;
    }
    resolved_ = true;
    events_.reset();
    event = DeferredToolResultEvent{
        .turn_id = turn_id_,
        .call = std::move(call_),
        .round = round_,
        .index = index_,
        .outcome = std::move(outcome),
    };
  }
  const DeferredQueueLimits limits{
      .max_value_bytes =
          remaining_exchange_bytes_ != nullptr
              ? remaining_exchange_bytes_->load(std::memory_order_relaxed)
              : std::numeric_limits<std::size_t>::max(),
      .max_error_bytes = max_deferred_error_bytes_,
  };
  return queue->push_deferred(std::move(event), limits);
}

void DeferredReplyState::drop() noexcept {
  if (cancel_token_.stop_requested()) {
    return;
  }
  std::shared_ptr<EventQueue> queue;
  DeferredToolResultEvent event;
  {
    const std::scoped_lock lock{mutex_};
    if (resolved_ || dropped_) {
      return;
    }
    if (in_handler_) {
      dropped_ = true;
      return;
    }
    if (cancel_token_.stop_requested()) {
      resolved_ = true;
      events_.reset();
      return;
    }
    queue = events_.lock();
    if (!queue) {
      resolved_ = true;
      events_.reset();
      return;
    }
    resolved_ = true;
    events_.reset();
    event = DeferredToolResultEvent{
        .turn_id = turn_id_,
        .call = std::move(call_),
        .round = round_,
        .index = index_,
        .outcome = DeferredOutcome{.kind = DeferredOutcomeKind::dropped},
    };
  }
  try {
    static_cast<void>(queue->push_deferred(std::move(event), DeferredQueueLimits{}));
  } catch (...) {
  }
}

std::optional<DeferredOutcome>
DeferredReplyState::finish_handler(ToolCallBlock& call,
                                   std::optional<Error> caught_exception,
                                   const bool caught_unknown) {
  const std::scoped_lock lock{mutex_};
  in_handler_ = false;
  if (resolved_) {
    return std::move(inline_outcome_);
  }
  if (caught_exception) {
    resolved_ = true;
    events_.reset();
    return DeferredOutcome{
        .kind = DeferredOutcomeKind::tool_error,
        .error = std::move(*caught_exception),
    };
  }
  if (caught_unknown) {
    resolved_ = true;
    events_.reset();
    return DeferredOutcome{.kind = DeferredOutcomeKind::unknown_exception};
  }
  if (dropped_) {
    resolved_ = true;
    events_.reset();
    return DeferredOutcome{.kind = DeferredOutcomeKind::dropped};
  }
  call_ = std::move(call);
  return std::nullopt;
}

void DeferredReplyState::abort() noexcept {
  const std::scoped_lock lock{mutex_};
  in_handler_ = false;
  resolved_ = true;
  events_.reset();
}

DeferredReplyHandle::DeferredReplyHandle(
    std::shared_ptr<DeferredReplyState> state) noexcept
    : state_(std::move(state)) {}

DeferredReplyHandle::~DeferredReplyHandle() { drop(); }

DeferredReplyHandle&
DeferredReplyHandle::operator=(DeferredReplyHandle&& other) noexcept {
  if (this != &other) {
    drop();
    state_ = std::move(other.state_);
  }
  return *this;
}

bool DeferredReplyHandle::active() const noexcept {
  return state_ != nullptr && state_->active();
}

bool DeferredReplyHandle::cancelled() const noexcept {
  return state_ != nullptr && state_->cancelled();
}

std::stop_token DeferredReplyHandle::stop_token() const noexcept {
  return state_ != nullptr ? state_->stop_token() : std::stop_token{};
}

bool DeferredReplyHandle::complete_json(schemacpp::Json value) {
  return state_ != nullptr && state_->resolve_json(std::move(value));
}

bool DeferredReplyHandle::fail(Error error) {
  return state_ != nullptr && state_->resolve_error(std::move(error));
}

bool DeferredReplyHandle::fail_exception(const std::exception& thrown) {
  return state_ != nullptr && state_->resolve_error(handler_exception(thrown));
}

bool DeferredReplyHandle::fail_unknown_exception() {
  return state_ != nullptr && state_->resolve_unknown_exception();
}

void DeferredReplyHandle::drop() noexcept {
  if (state_ != nullptr) {
    state_->drop();
    state_.reset();
  }
}

DeferredReplyHandle DeferredReplySource::make_handle() {
  assert(session_ != nullptr);
  assert(session_->cancel_source != nullptr);
  assert(session_->deferred_budget != nullptr);
  if (!session_->cancel_source->stop_possible()) {
    *session_->cancel_source = std::stop_source{};
  }
  if (!*session_->deferred_budget) {
    *session_->deferred_budget =
        std::make_shared<std::atomic<std::size_t>>(session_->remaining_exchange_bytes);
  }
  session_->state = std::make_shared<DeferredReplyState>(
      session_->turn_id, session_->round, session_->index,
      session_->max_tool_result_bytes, session_->max_deferred_error_bytes,
      *session_->deferred_budget, session_->cancel_source->get_token(),
      session_->events);
  return DeferredReplyHandle{session_->state};
}

// What the host is told when a handler throws, staged as schemacpp::ToolSet::invoke
// stages it. The empty model_message keeps the exception's text from the model.
Error handler_exception(const std::exception& thrown) {
  auto error = make_error(ErrorCategory::tool,
                          std::string{"uncaught exception: "}.append(thrown.what()));
  error.tool_stage = schemacpp::ErrorStage::exception;
  return error;
}

Result<ToolResultBlock> error_result(const ToolCallBlock& call,
                                     const std::string_view message,
                                     const std::size_t max_result_bytes) {
  auto payload = make_json_error_object(message);
  if (payload.text.size() > max_result_bytes) {
    payload = make_json_error_object("tool execution failed");
  }
  if (payload.text.size() > max_result_bytes) {
    return std::unexpected(
        make_error(ErrorCategory::resource_limit,
                   "tool error result exceeds the configured byte limit"));
  }
  return ToolResultBlock{
      .tool_call_id = call.id,
      .result = std::move(payload),
      .is_error = true,
  };
}

Result<ToolResultBlock> unknown_tool_result(const ToolSnapshot& snapshot,
                                            const ToolCallBlock& call,
                                            const std::size_t max_result_bytes) {
  return error_result(call, unknown_tool_message(snapshot, call.name),
                      max_result_bytes);
}

Result<ToolResultBlock>
settle_deferred_outcome(const ToolCallBlock& call, DeferredOutcome outcome,
                        const std::size_t max_result_bytes,
                        std::optional<Error>* const handler_error) {
  switch (outcome.kind) {
  case DeferredOutcomeKind::value:
    return successful_result(call, outcome.value, max_result_bytes);
  case DeferredOutcomeKind::oversized:
    return std::unexpected(oversized_result());
  case DeferredOutcomeKind::exchange_limit:
    return std::unexpected(
        make_error(ErrorCategory::resource_limit,
                   "tool results exceed the remaining Conversation byte limit"));
  case DeferredOutcomeKind::error_queue_limit:
    return std::unexpected(
        make_error(ErrorCategory::resource_limit,
                   "deferred tool error exceeds the configured queue limit"));
  case DeferredOutcomeKind::tool_error: {
    auto result = error_result(call,
                               outcome.error.model_message.empty()
                                   ? handler_failed_message
                                   : std::string_view{outcome.error.model_message},
                               max_result_bytes);
    if (handler_error != nullptr) {
      *handler_error = std::move(outcome.error);
    }
    return result;
  }
  case DeferredOutcomeKind::dropped: {
    auto result = error_result(call, handler_failed_message, max_result_bytes);
    if (handler_error != nullptr) {
      auto error = make_error(ErrorCategory::tool,
                              "deferred tool reply was dropped without resolving");
      error.tool_stage = schemacpp::ErrorStage::handler;
      *handler_error = std::move(error);
    }
    return result;
  }
  case DeferredOutcomeKind::unknown_exception:
    return error_result(call, handler_failed_message, max_result_bytes);
  }
  return error_result(call, handler_failed_message, max_result_bytes);
}

Result<ToolResultBlock>
dispatch_tool_handler(DispatchedToolHandler& handler, const ToolCallBlock& call,
                      const ToolCallContext& context,
                      const std::size_t max_result_bytes,
                      std::optional<Error>* const handler_error) {
  auto invoked = invoke_host_callable([&]() -> Result<schemacpp::Json> {
    try {
      return handler(context, call.arguments);
    } catch (const std::exception& thrown) {
      return std::unexpected(handler_exception(thrown));
    }
  });
  if (!invoked) {
    return error_result(call, handler_failed_message, max_result_bytes);
  }
  if (!*invoked) {
    // Only text the handler deliberately published travels on; `message` and any
    // exception text stay on the host side of the boundary.
    auto result = error_result(call,
                               invoked->error().model_message.empty()
                                   ? handler_failed_message
                                   : std::string_view{invoked->error().model_message},
                               max_result_bytes);
    if (handler_error != nullptr) {
      *handler_error = std::move(invoked->error());
    }
    return result;
  }
  return successful_result(call, **invoked, max_result_bytes);
}

Result<ToolResultBlock> dispatch_tool(const ToolSnapshot& snapshot,
                                      const ToolCallBlock& call,
                                      const ToolCallContext& context,
                                      const std::size_t max_result_bytes,
                                      std::optional<Error>* const handler_error) {
  const auto* const registration = find_tool(snapshot, call.name);
  if (registration == nullptr) {
    return unknown_tool_result(snapshot, call, max_result_bytes);
  }
  assert(registration->handler);
  return dispatch_tool_handler(registration->handler, call, context, max_result_bytes,
                               handler_error);
}

} // namespace harnesscpp::detail
