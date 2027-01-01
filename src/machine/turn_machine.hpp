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
#include <schemacpp/json.hpp>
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
  awaiting_answer,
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
  MachineTimePoint window_end{};
};

struct PublishToolBatch {
  std::vector<ToolCallEvent> calls{};
};

// Asks the host for its verdict on a candidate answer.
struct PublishAnswer {
  AnswerEvent candidate{};
};

using MachineAction = std::variant<IssueModelRequest, ScheduleRetryWake,
                                   PublishToolBatch, PublishAnswer, WorkerEvent>;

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
  // The issued request goes out now. It may have waited for a free slot, and that wait
  // does not use up the retry window.
  void on_attempt_started(MachineTimePoint observed_at) noexcept;
  // Nothing for a typed turn, whose text is a candidate answer or a reply that will be
  // thrown away.
  [[nodiscard]] std::optional<TextDeltaEvent> on_text_delta(std::string text);
  void on_semantic_output() noexcept;
  [[nodiscard]] std::optional<MachineAction>
  on_model_completed(ModelResponse response, MachineTimePoint observed_at);
  [[nodiscard]] std::optional<MachineAction>
  on_attempt_failed(Error error, MachineTimePoint observed_at,
                    std::optional<std::chrono::milliseconds> retry_after = std::nullopt,
                    double jitter_sample = 0.0);
  [[nodiscard]] std::optional<MachineAction>
  on_retry_wake(MachineTimePoint observed_at);
  [[nodiscard]] std::optional<MachineAction>
  on_tool_result(ToolResultBlock result, MachineTimePoint observed_at);
  // The host's verdict on the published answer: what is wrong with it, or nothing.
  [[nodiscard]] std::optional<MachineAction>
  on_answer_verdict(std::optional<std::string> rejection, MachineTimePoint observed_at);
  // The host could not take the published batch or answer, or could not produce a
  // result.
  [[nodiscard]] std::optional<MachineAction> on_host_failure(Error error);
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
    std::vector<ThinkingBlock> thinking{};
    std::vector<PendingToolCall> calls{};
    std::size_t results_received{};
    std::string provider_request_id{};
  };

  struct AwaitingAnswerState {
    ModelResponse response{};
    schemacpp::Json answer{};
  };

  using StateData = std::variant<std::monostate, RetryWaitState, AwaitingToolState,
                                 AwaitingAnswerState>;

  [[nodiscard]] MachineAction start_request(MachineTimePoint observed_at);
  [[nodiscard]] MachineAction issue_attempt();
  // Whether the answer format is held back because this dialect cannot send it beside
  // the tools.
  [[nodiscard]] bool answer_deferred() const noexcept;
  // Trades the tools for the answer format held back so far.
  void offer_answer_format();
  // Asks again after a reply that cannot be sent back, which costs a round.
  [[nodiscard]] MachineAction repeat_request(std::string provider_request_id,
                                             MachineTimePoint observed_at);
  // Publishes the response's text for the host's verdict, or rejects it here when it is
  // not a JSON object.
  [[nodiscard]] MachineAction begin_answer(ModelResponse response,
                                           MachineTimePoint observed_at);
  // Sends a rejected answer back to the model, which costs a round.
  [[nodiscard]] MachineAction reject_answer(ModelResponse response,
                                            std::string_view reason,
                                            MachineTimePoint observed_at);
  [[nodiscard]] MachineAction fail_without_answer(std::string provider_request_id,
                                                  std::string provider_detail = {},
                                                  std::string provider_message = {});
  // Commits the response as the round's assistant message and publishes one
  // dispatch per tool call it carries, with that call's argument error.
  [[nodiscard]] MachineAction
  begin_tool_round(ModelResponse response,
                   std::vector<std::optional<Error>> argument_errors);
  // Closes a round once every result is in and resends the transcript.
  [[nodiscard]] MachineAction finish_tool_round(AwaitingToolState& awaiting,
                                                MachineTimePoint observed_at);
  [[nodiscard]] MachineAction
  complete_turn(ModelResponse response, std::vector<ToolCallBlock> unexecuted = {},
                std::optional<schemacpp::Json> answer = std::nullopt);
  // Ends the turn at the round limit instead of failing it: the response's text
  // is committed and its calls are handed back undispatched.
  [[nodiscard]] MachineAction complete_at_round_limit(ModelResponse response);
  [[nodiscard]] MachineAction finish_error(Error error);
  [[nodiscard]] MachineAction fail_response(ErrorCategory category, std::string message,
                                            std::string provider_request_id);
  // Validates the model response and rewrites each tool call in place with its
  // canonical arguments, so the committed assistant message and the dispatched
  // call carry the same bytes. Returns one element per tool call, engaged where the
  // model has to correct its arguments; the blocks stay in the response rather than
  // being copied out.
  [[nodiscard]] Result<std::vector<std::optional<Error>>>
  validate_response(ModelResponse& response) const;
  [[nodiscard]] ModelRequest& mutable_request();
  // Counts one more round, unless the turn has none left.
  [[nodiscard]] bool spend_round() noexcept;
  [[nodiscard]] bool add_usage(const Usage& usage) noexcept;
  [[nodiscard]] bool reserve_exchange_bytes(std::size_t bytes) noexcept;
  [[nodiscard]] bool reserve_thinking_bytes(std::size_t bytes) noexcept;
  void release_held_thinking();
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
  // When the current model request's retry window closes. It opens when the request is
  // issued, and again when its first attempt goes out.
  MachineTimePoint retry_window_end_{};
  std::uint32_t attempt_count_{};
  std::uint32_t request_attempt_count_{};
  std::uint32_t tool_round_count_{};
  std::uint32_t tool_call_count_{};
  std::uint32_t answer_attempt_count_{};
  std::size_t exchange_payload_bytes_{};
  // Intra-turn reasoning bytes held only until the turn completes; bounded
  // independently so temporary reasoning never takes committed Conversation bytes.
  std::size_t held_thinking_bytes_{};
  Usage usage_{};
  // Every call ID published this turn, so no ID is answered twice.
  std::vector<std::string> dispatched_tool_ids_{};
  // Set for a typed turn, also while its requests do not carry the format yet.
  std::shared_ptr<const AnswerFormat> answer_format_{};
  // Where each rejected answer stands in the request's messages. Its correction
  // follows it, and neither is committed.
  std::vector<std::size_t> rejected_answers_{};
};

} // namespace harnesscpp::detail
