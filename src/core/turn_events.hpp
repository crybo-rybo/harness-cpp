#pragma once

#include "core/model.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

using MachineTimePoint = std::chrono::steady_clock::time_point;

struct TextDeltaEvent {
  TurnId turn_id{};
  std::string text{};
};

struct ToolCallEvent {
  TurnId turn_id{};
  ToolCallBlock call{};
  // What is wrong with the arguments the model sent. The call then holds `{}` in their
  // place and is answered with this instead of running.
  std::optional<Error> argument_error{};
  std::size_t remaining_exchange_bytes{std::numeric_limits<std::size_t>::max()};
  std::uint32_t round{};
  std::uint32_t index{};
};

enum class DeferredOutcomeKind : std::uint8_t {
  value,
  tool_error,
  oversized,
  exchange_limit,
  error_queue_limit,
  dropped,
  unknown_exception,
};

struct DeferredOutcome {
  DeferredOutcomeKind kind{DeferredOutcomeKind::dropped};
  schemacpp::Json value{};
  Error error{};
};

// Resolution of a deferred tool call handed back to the host thread for validation,
// byte-budget charging, observation, and worker notification inside update().
struct DeferredToolResultEvent {
  TurnId turn_id{};
  ToolCallBlock call{};
  std::uint32_t round{};
  std::uint32_t index{};
  DeferredOutcome outcome{};
};

// A typed turn's candidate answer, a canonical JSON object for the host thread to
// validate.
struct AnswerEvent {
  TurnId turn_id{};
  schemacpp::Json answer{};
};

// The machine's completion, plus the text the pump derives from it. The pump moves
// `transcript` into the Conversation and fills `text` with the final assistant text
// for the completion callback, unless `structured` holds the turn's answer. The
// transcript opens with the turn's user message. It and the calls dropped at the
// tool-round limit are already reserved against the Conversation budget - the user
// message by send(), the rest by the machine - so the queue charges neither them
// nor `text` and `structured`, which repeat the transcript's last message.
struct CompletionEvent {
  TurnId turn_id{};
  std::vector<Message> transcript{};
  FinishReason finish_reason{FinishReason::unknown};
  Usage usage{};
  std::uint32_t attempt_count{};
  std::string provider_request_id{};
  std::uint32_t tool_round_count{};
  std::uint32_t tool_call_count{};
  // Calls the final response asked for and the loop never dispatched, carried to
  // the host so it can see what the round limit cost it. They are deliberately
  // absent from the transcript: nothing ran, so nothing may be committed.
  std::vector<ToolCallBlock> unexecuted_tool_calls{};
  std::uint32_t answer_attempt_count{};
  std::optional<schemacpp::Json> structured{};
  std::string text{};
};

struct ErrorEvent {
  TurnId turn_id{};
  Error error{};
};

struct CancelledEvent {
  TurnId turn_id{};
};

using WorkerEvent =
    std::variant<TextDeltaEvent, ToolCallEvent, DeferredToolResultEvent, AnswerEvent,
                 CompletionEvent, ErrorEvent, CancelledEvent>;

[[nodiscard]] inline TurnId event_turn_id(const WorkerEvent& event) noexcept {
  return std::visit([](const auto& value) { return value.turn_id; }, event);
}

} // namespace harnesscpp::detail
