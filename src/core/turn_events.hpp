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

// What the host thread does with a published call. Only `tool` reaches a handler,
// the per-turn call limit, and the host's tool hooks; the other two are calls to
// a typed turn's response tool, which harness-cpp answers itself.
enum class ToolCallRole : std::uint8_t {
  // A registered (or unknown) tool: dispatched as usual.
  tool,
  // The response's only call, to the response tool: its arguments are the
  // candidate answer, validated on the host thread.
  answer,
  // A response-tool call made beside other calls, or more than once: refused
  // with a tool error telling the model to call it on its own.
  misplaced_answer,
};

struct TextDeltaEvent {
  TurnId turn_id{};
  std::string text{};
};

struct ToolCallEvent {
  TurnId turn_id{};
  ToolCallBlock call{};
  std::size_t remaining_exchange_bytes{std::numeric_limits<std::size_t>::max()};
  std::uint32_t round{};
  std::uint32_t index{};
  ToolCallRole role{ToolCallRole::tool};
};

// The machine's completion, plus the two values the pump derives from it. The
// pump moves `transcript` into the Conversation and fills `text` with the final
// assistant text for the completion callback. The transcript opens with the
// turn's user message. It and the calls dropped at the tool-round limit are
// already reserved against the Conversation budget - the user message by send(),
// the rest by the machine - so the queue charges neither them nor `text`. An
// answered turn's transcript ends with the answer's text block; the pump copies
// it into `structured` and leaves it out of `text`, uncharged for the same reason.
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
  // True when the turn ended on an accepted answer. The transcript's final
  // assistant message then ends with a text block holding the answer's canonical
  // JSON, which stands in for the response-tool call, and the transcript holds no
  // rejected attempt.
  bool answered{false};
  std::uint32_t answer_attempt_count{};
  std::string text{};
  std::optional<schemacpp::Json> structured{};
};

struct ErrorEvent {
  TurnId turn_id{};
  Error error{};
};

struct CancelledEvent {
  TurnId turn_id{};
};

using WorkerEvent = std::variant<TextDeltaEvent, ToolCallEvent, CompletionEvent,
                                 ErrorEvent, CancelledEvent>;

[[nodiscard]] inline TurnId event_turn_id(const WorkerEvent& event) noexcept {
  return std::visit([](const auto& value) { return value.turn_id; }, event);
}

} // namespace harnesscpp::detail
