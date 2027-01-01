#include "runtime/queue.hpp"

#include <algorithm>
#include <cassert>
#include <ranges>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace harnesscpp::detail {
namespace {

// The text an error's issues carry: reasons, unknown keys and path segments.
[[nodiscard]] std::size_t issue_payload_bytes(const Error& error) noexcept {
  std::size_t bytes = 0;
  for (const auto& issue : error.issues) {
    bytes = saturating_payload_add(bytes, issue.reason.size());
    if (issue.unknown_key) {
      bytes = saturating_payload_add(bytes, issue.unknown_key->size());
    }
    for (const auto& segment : issue.path) {
      if (const auto* key = std::get_if<std::string>(&segment)) {
        bytes = saturating_payload_add(bytes, key->size());
      }
    }
  }
  return bytes;
}

[[nodiscard]] std::size_t error_payload_bytes(const Error& error) noexcept {
  return saturating_payload_add(
      saturating_payload_add(
          saturating_payload_add(
              saturating_payload_add(
                  saturating_payload_add(error.message.size(),
                                         error.provider_detail.size()),
                  error.provider_message.size()),
              error.provider_request_id.size()),
          error.model_message.size()),
      issue_payload_bytes(error));
}

[[nodiscard]] std::size_t tool_call_bytes(const ToolCallEvent& event) noexcept {
  const auto call_bytes = content_payload_bytes(event.call);
  return event.argument_error
             ? saturating_payload_add(call_bytes,
                                      error_payload_bytes(*event.argument_error))
             : call_bytes;
}

} // namespace

std::size_t event_payload_bytes(const WorkerEvent& event) noexcept {
  return std::visit(
      [](const auto& value) -> std::size_t {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, TextDeltaEvent>) {
          return value.text.size();
        } else if constexpr (std::is_same_v<Event, ToolCallEvent>) {
          return tool_call_bytes(value);
        } else if constexpr (std::is_same_v<Event, AnswerEvent>) {
          return value.answer.text.size();
        } else if constexpr (std::is_same_v<Event, CompletionEvent>) {
          // The transcript and the calls dropped at the tool-round limit are
          // already reserved against the Conversation budget, and delivery only
          // moves them into the Conversation and to the host; the queue charges
          // delivery buffering only.
          return value.provider_request_id.size();
        } else if constexpr (std::is_same_v<Event, ErrorEvent>) {
          return error_payload_bytes(value.error);
        } else if constexpr (std::is_same_v<Event, DeferredToolResultEvent>) {
          // Deferred tool results are bounded by max_tool_result_bytes and
          // max_conversation_bytes (not the worker's streamed-event queue budget),
          // and at most one resolution can exist per admitted in-flight deferred call.
          return 0;
        } else {
          return 0;
        }
      },
      event);
}

CommandQueue::CommandQueue(std::shared_ptr<CurlTransport> transport)
    : transport_(std::move(transport)) {}

void CommandQueue::push(WorkerCommand command) {
  {
    const std::scoped_lock lock{mutex_};
    values_.push_back(std::move(command));
  }
  if (transport_) {
    transport_->wake();
  }
}

std::optional<WorkerCommand> CommandQueue::try_pop() {
  const std::scoped_lock lock{mutex_};
  if (values_.empty()) {
    return std::nullopt;
  }
  auto command = std::move(values_.front());
  values_.pop_front();
  return command;
}

std::size_t CommandQueue::size() const {
  const std::scoped_lock lock{mutex_};
  return values_.size();
}

// One lookup decides and applies the charge.
bool EventQueue::charge(const TurnId turn_id, const std::size_t payload_bytes,
                        const std::size_t max_bytes_per_turn) {
  const auto found = bytes_by_turn_.find(turn_id);
  const auto queued_bytes =
      found == bytes_by_turn_.end() ? std::size_t{0} : found->second;
  if (queued_bytes > max_bytes_per_turn ||
      payload_bytes > max_bytes_per_turn - queued_bytes) {
    return false;
  }
  if (found == bytes_by_turn_.end()) {
    bytes_by_turn_.emplace(turn_id, payload_bytes);
  } else {
    found->second = queued_bytes + payload_bytes;
  }
  return true;
}

// Only the turn's newest event can take more text, so its events stay in order. Events
// of other turns in between do not matter. Without looking past them, turns that stream
// at the same time would queue one event for each delta, and an event costs far more
// memory than the few bytes charged for it. The scan is short, because it is what keeps
// a turn to one queued delta.
bool EventQueue::coalesce_delta(const TextDeltaEvent& event,
                                const std::size_t max_bytes_per_turn) {
  const auto newest_first = values_ | std::views::reverse;
  const auto newest = std::ranges::find(newest_first, event.turn_id, event_turn_id);
  if (newest == newest_first.end()) {
    return false;
  }
  auto* previous = std::get_if<TextDeltaEvent>(&*newest);
  if (previous == nullptr ||
      !charge(event.turn_id, event.text.size(), max_bytes_per_turn)) {
    return false;
  }
  previous->text += event.text;
  return true;
}

bool EventQueue::push(WorkerEvent event, const std::size_t max_bytes_per_turn) {
  {
    const std::scoped_lock lock{mutex_};
    if (const auto* delta = std::get_if<TextDeltaEvent>(&event);
        delta != nullptr && coalesce_delta(*delta, max_bytes_per_turn)) {
      return true;
    }

    const auto turn_id = event_turn_id(event);
    if (!charge(turn_id, event_payload_bytes(event), max_bytes_per_turn)) {
      return false;
    }
    values_.push_back(std::move(event));
  }
  ready_.notify_one();
  return true;
}

bool EventQueue::push_batch(std::vector<ToolCallEvent> events,
                            const std::size_t max_bytes_per_turn) {
  assert(!events.empty());
  const auto turn_id = events.front().turn_id;
  std::size_t payload_bytes = 0;
  for (const auto& event : events) {
    assert(event.turn_id == turn_id);
    payload_bytes = saturating_payload_add(payload_bytes, tool_call_bytes(event));
  }
  {
    const std::scoped_lock lock{mutex_};
    if (!charge(turn_id, payload_bytes, max_bytes_per_turn)) {
      return false;
    }
    for (auto& event : events) {
      values_.emplace_back(std::move(event));
    }
  }
  ready_.notify_one();
  return true;
}

bool EventQueue::push_deferred(DeferredToolResultEvent event) {
  {
    const std::scoped_lock lock{mutex_};
    if (deferred_closed_) {
      return false;
    }
    values_.emplace_back(std::move(event));
  }
  ready_.notify_one();
  return true;
}

void EventQueue::close_deferred() noexcept {
  const std::scoped_lock lock{mutex_};
  deferred_closed_ = true;
}

void EventQueue::release(const WorkerEvent& event) {
  release(event_turn_id(event), event_payload_bytes(event));
}

void EventQueue::release(const TurnId turn_id, const std::size_t payload_bytes) {
  const std::scoped_lock lock{mutex_};
  const auto found = bytes_by_turn_.find(turn_id);
  if (found == bytes_by_turn_.end()) {
    return;
  }
  found->second -= std::min(found->second, payload_bytes);
  if (found->second == 0) {
    bytes_by_turn_.erase(found);
  }
}

std::optional<WorkerEvent> EventQueue::try_pop() {
  const std::scoped_lock lock{mutex_};
  if (values_.empty()) {
    return std::nullopt;
  }
  auto event = std::move(values_.front());
  values_.pop_front();
  return event;
}

std::size_t EventQueue::size() const {
  const std::scoped_lock lock{mutex_};
  return values_.size();
}

void EventQueue::wait_for_data() {
  std::unique_lock lock{mutex_};
  ready_.wait(lock, [this] { return !values_.empty(); });
}

} // namespace harnesscpp::detail
