#pragma once

#include "core/model.hpp"
#include "core/turn_events.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

enum class MachinePhase : std::uint8_t {
  queued,
  awaiting_model,
  streaming,
  retry_wait,
  awaiting_tool,
  terminal,
};

// Tells the worker to send one model request. The request is shared rather than
// copied, because retries and tool rounds resend the same conversation; the
// machine copies it before any change while an attempt still holds it, so the
// snapshot an attempt is reading never changes underneath it.
struct IssueModelRequest {
  TurnId turn_id{};
  std::shared_ptr<const ModelRequest> request{};
};

struct ScheduleRetryWake {
  MachineTimePoint deadline{};
};

struct PublishToolBatch {
  std::vector<ToolCallEvent> calls{};
};

using MachineAction =
    std::variant<IssueModelRequest, ScheduleRetryWake, PublishToolBatch, WorkerEvent>;

// The worker sets every field for each turn: max_exchange_bytes from what the
// Conversation byte limit leaves after the user message, the rest from Config.
struct ToolLoopPolicy {
  std::uint32_t max_rounds{};
  std::optional<std::uint32_t> max_tool_calls{};
  std::size_t max_argument_bytes{};
  std::size_t max_exchange_bytes{std::numeric_limits<std::size_t>::max()};
  ToolRoundLimitPolicy limit_policy{ToolRoundLimitPolicy::fail};
};

class TurnMachine {
public:
  TurnMachine(TurnId turn_id, ModelRequest request, RetryPolicy retry_policy,
              ToolLoopPolicy tool_policy);

  [[nodiscard]] std::optional<MachineAction> begin(MachineTimePoint observed_at);
  [[nodiscard]] std::optional<TextDeltaEvent> on_text_delta(std::string text);
  void on_semantic_output() noexcept;
  [[nodiscard]] std::optional<MachineAction> on_model_completed(ModelResponse response);
  [[nodiscard]] std::optional<MachineAction>
  on_attempt_failed(Error error, MachineTimePoint observed_at,
                    std::optional<std::chrono::milliseconds> retry_after = std::nullopt,
                    double jitter_sample = 0.0);
  [[nodiscard]] std::optional<MachineAction>
  on_retry_wake(MachineTimePoint observed_at);
  [[nodiscard]] std::optional<MachineAction>
  on_tool_result(ToolResultBlock result, MachineTimePoint observed_at);
  [[nodiscard]] std::optional<MachineAction> on_tool_failure(Error error);
  [[nodiscard]] std::optional<MachineAction>
  on_answer_accepted(std::string_view call_id);
  [[nodiscard]] std::optional<MachineAction> cancel();

  [[nodiscard]] MachinePhase phase() const noexcept;
  [[nodiscard]] std::uint32_t attempt_count() const noexcept;

private:
  struct RetryWaitState {
    MachineTimePoint deadline{};
    Error last_error{};
  };

  // The dispatched call's identity and the result that answers it. The block
  // itself is not held here: the committed assistant message already owns every
  // block of the round, and matching a result needs nothing but the ID.
  struct PendingToolCall {
    std::string id{};
    std::optional<ToolResultBlock> result{};
  };

  struct AwaitingToolState {
    Message assistant{};
    std::vector<PendingToolCall> calls{};
    std::size_t results_received{};
    std::string provider_request_id{};
    // The round's only call is a candidate answer. Its acceptance ends the turn;
    // its rejection makes the round an ordinary one, counted only then.
    bool answer_candidate{false};
  };

  using StateData = std::variant<std::monostate, RetryWaitState, AwaitingToolState>;

  [[nodiscard]] MachineAction start_request(MachineTimePoint observed_at);
  [[nodiscard]] MachineAction issue_attempt();
  // A typed turn's response: it must call a tool, and only a lone response-tool
  // call can end the turn, so every other shape at the round limit fails it.
  [[nodiscard]] MachineAction typed_response(ModelResponse response,
                                             std::size_t call_count);
  // Commits the response as the round's assistant message and publishes one
  // dispatch per tool call it carries. A candidate answer's round is counted only
  // once the answer is rejected.
  [[nodiscard]] MachineAction begin_tool_round(ModelResponse response,
                                               bool answer_candidate = false);
  // Closes a round once every result is in and resends the transcript.
  [[nodiscard]] MachineAction finish_tool_round(AwaitingToolState& awaiting,
                                                MachineTimePoint observed_at);
  [[nodiscard]] MachineAction complete_turn(ModelResponse response,
                                            std::vector<ToolCallBlock> unexecuted = {});
  // Ends the turn on an accepted answer: the response-tool call becomes a text
  // block holding its arguments, so no call is committed without a result, and
  // rejected attempts leave the transcript, so no committed block names the
  // response tool.
  [[nodiscard]] MachineAction complete_with_answer(AwaitingToolState& awaiting);
  // Appends the final assistant message, already reserved, and publishes the
  // commit.
  [[nodiscard]] MachineAction commit_transcript(Message assistant,
                                                FinishReason finish_reason,
                                                std::string provider_request_id,
                                                std::vector<ToolCallBlock> unexecuted,
                                                bool answered);
  // Ends the turn at the round limit instead of failing it: the response's text
  // is committed and its calls are handed back undispatched.
  [[nodiscard]] MachineAction complete_at_round_limit(ModelResponse response);
  [[nodiscard]] MachineAction finish_error(Error error);
  [[nodiscard]] MachineAction fail_response(ErrorCategory category, std::string message,
                                            std::string provider_request_id);
  // Validates the model response and rewrites each tool call in place with its
  // canonical arguments, so the committed assistant message and the dispatched
  // call carry the same bytes. Returns how many tool calls the response carries;
  // the blocks stay in the response rather than being copied out.
  [[nodiscard]] Result<std::size_t> validate_response(ModelResponse& response) const;
  [[nodiscard]] ModelRequest& mutable_request();
  [[nodiscard]] bool add_usage(const Usage& usage) noexcept;
  [[nodiscard]] bool reserve_exchange_bytes(std::size_t bytes) noexcept;
  [[nodiscard]] Error correlate(Error error) const;

  TurnId turn_id_{};
  // The turn's one transcript: the user message the turn opened with, every
  // committed tool round, and finally the assistant reply that ends it. The
  // machine resends it and hands it to the pump; nothing else holds a second
  // copy.
  std::shared_ptr<ModelRequest> request_{};
  RetryPolicy retry_policy_{};
  ToolLoopPolicy tool_policy_{};
  MachinePhase phase_{MachinePhase::queued};
  StateData state_data_{};
  // When the current model request's retry window closes; set by start_request.
  MachineTimePoint retry_window_end_{};
  std::uint32_t attempt_count_{};
  std::uint32_t request_attempt_count_{};
  std::uint32_t tool_round_count_{};
  // Host tool calls, and response-tool calls, published across the turn.
  std::uint32_t tool_call_count_{};
  std::uint32_t answer_attempt_count_{};
  std::size_t exchange_payload_bytes_{};
  Usage usage_{};
  // Every call ID published this turn, response-tool calls included, so no ID is
  // answered twice.
  std::vector<std::string> dispatched_tool_ids_{};
  // Name of the response tool of a typed turn; empty for an untyped one.
  std::string answer_tool_{};
};

} // namespace harnesscpp::detail
