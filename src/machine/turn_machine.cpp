#include "machine/turn_machine.hpp"

#include "kernel/json_text.hpp"
#include "kernel/retry.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp::detail {
namespace {

// The deepest tool-call arguments harness-cpp accepts. An Anthropic request holds them
// five levels down (body, messages, message, content, block), and so does a
// conversation document, and schemacpp bounds the nesting of the whole text of
// either.
constexpr std::size_t max_tool_argument_depth = schemacpp::max_json_depth - 5;

// A negative delay counts as zero. The clock's period is usually far finer than
// a millisecond, so converting the delay to it overflows long before the
// clock's range does; either overflow saturates at the clock's maximum.
[[nodiscard]] MachineTimePoint
saturating_deadline(const MachineTimePoint started,
                    const std::chrono::milliseconds delay) noexcept {
  using Duration = MachineTimePoint::duration;
  if (delay > std::chrono::floor<std::chrono::milliseconds>(Duration::max())) {
    return MachineTimePoint::max();
  }
  const auto converted = delay <= std::chrono::milliseconds::zero()
                             ? Duration::zero()
                             : std::chrono::duration_cast<Duration>(delay);
  const auto elapsed = started.time_since_epoch();
  if (elapsed > Duration::zero() && converted > Duration::max() - elapsed) {
    return MachineTimePoint::max();
  }
  return started + converted;
}

// Canonicalizes the call where the response holds it, so a round's arguments, up
// to max_argument_bytes each, are never copied to be checked. The limit applies
// to the canonical text, which is what harness-cpp stores and sends back: a provider's
// raw text can be padded with whitespace or spell numbers more briefly, such as
// `1e15` for `1000000000000000`. The raw text needs no bound of its own here:
// the response, event, and streamed-argument byte limits already bound what is
// parsed.
[[nodiscard]] Status validate_call(ToolCallBlock& call,
                                   const std::vector<std::string>& response_ids,
                                   const std::vector<std::string>& dispatched_ids,
                                   const std::size_t max_argument_bytes) {
  if (call.id.empty() || call.name.empty()) {
    return std::unexpected(
        Error{.category = ErrorCategory::protocol,
              .message = "tool calls require non-empty IDs and names"});
  }
  if (std::ranges::contains(response_ids, call.id) ||
      std::ranges::contains(dispatched_ids, call.id)) {
    return std::unexpected(
        Error{.category = ErrorCategory::protocol,
              .message = "tool-call IDs must be unique within a turn"});
  }
  // A call may stream no argument text at all, which means no arguments.
  // Canonicalization collapses repeated names. Reject ambiguity before a tool, answer
  // validator or approval callback can see the surviving value.
  auto arguments = parse_json_object(
      call.arguments.text.empty() ? std::string_view{"{}"} : call.arguments.text,
      ErrorCategory::protocol, "tool-call arguments must be a JSON object",
      {.reject_duplicate_keys = true});
  if (!arguments) {
    return std::unexpected(std::move(arguments.error()));
  }
  // Arguments are spliced into later request bodies and into the conversation
  // document, whose whole text must stay within the parser's nesting bound.
  if (arguments->depth() > max_tool_argument_depth) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message =
            "tool-call arguments nest arrays and objects too deeply to send back",
    });
  }
  auto canonical = arguments->to_json();
  if (canonical.text.size() > max_argument_bytes) {
    return std::unexpected(Error{
        .category = ErrorCategory::resource_limit,
        .message = "tool-call arguments exceed the configured byte limit",
    });
  }
  call.arguments = std::move(canonical);
  return {};
}

// Why a response that reached its token limit is unusable, or nullopt when it is
// not: only plain text that answers an untyped turn survives the cut. The arguments
// of a call are not looked at, since text cut at the limit can still be valid JSON.
[[nodiscard]] std::optional<std::string>
token_limit_message(const ModelResponse& response, const std::string_view answer_tool,
                    const std::optional<std::uint32_t> max_tokens) {
  const auto cut_call =
      std::ranges::any_of(response.content, [](const ContentBlock& block) {
        return std::holds_alternative<ToolCallBlock>(block);
      });
  if (response.finish_reason != FinishReason::length ||
      (!cut_call && answer_tool.empty() && !response.content.empty())) {
    return std::nullopt;
  }
  std::string message{"model output filled the model's context window"};
  if (!response.context_window_exceeded) {
    message = "model output reached its token limit (SamplingConfig::max_tokens";
    message.append(max_tokens ? " = " + std::to_string(*max_tokens)
                              : " is not set, so the server chose the limit");
    message.append(")");
  }
  message.append(" before ");
  if (cut_call) {
    message.append("finishing a tool call");
  } else if (answer_tool.empty()) {
    message.append("producing any text or tool call");
  } else {
    message.append("calling the response tool \"").append(answer_tool).append("\"");
  }
  if (response.content.empty() && !response.context_window_exceeded) {
    message.append("; reasoning tokens count toward the limit");
  }
  return message;
}

// An empty text block is representable on the wire - an Anthropic content block
// that opens and never receives a delta, for one - but nothing downstream can
// carry it: persistence rejects it and providers reject it on the next request.
// Dropping it here keeps the committed history encodable by construction.
void drop_empty_text_blocks(std::vector<ContentBlock>& content) {
  const auto removed = std::ranges::remove_if(content, [](const ContentBlock& block) {
    const auto* text = std::get_if<TextBlock>(&block);
    return text != nullptr && text->text.empty();
  });
  content.erase(removed.begin(), removed.end());
}

// Removes a message's blocks that belong to a response-tool call: the call
// itself in an assistant message, its result in a user message.
void erase_answer_blocks(Message& message, const std::string_view answer_tool,
                         const std::vector<std::string>& answer_ids) {
  std::erase_if(message.content, [&](const ContentBlock& block) {
    if (const auto* call = std::get_if<ToolCallBlock>(&block)) {
      return call->name == answer_tool;
    }
    const auto* result = std::get_if<ToolResultBlock>(&block);
    return result != nullptr && std::ranges::contains(answer_ids, result->tool_call_id);
  });
}

// Takes every rejected answer attempt out of an answered turn's transcript: the
// response-tool calls, their error results, and any message left empty. The
// response tool is offered only to typed turns, so committed history that named
// it would reach a later request that does not define it, and a provider may
// refuse tool blocks for a tool the request does not declare. Real tool calls and
// their results stay, so every committed call still has its result.
void strip_answer_attempts(std::vector<Message>& transcript,
                           const std::string_view answer_tool) {
  std::vector<std::string> answer_ids;
  for (const auto& message : transcript) {
    for (const auto& block : message.content) {
      const auto* call = std::get_if<ToolCallBlock>(&block);
      if (call != nullptr && call->name == answer_tool) {
        answer_ids.push_back(call->id);
      }
    }
  }
  if (answer_ids.empty()) {
    return;
  }
  for (auto& message : transcript) {
    erase_answer_blocks(message, answer_tool, answer_ids);
  }
  std::erase_if(transcript,
                [](const Message& message) { return message.content.empty(); });
}

} // namespace

TurnMachine::TurnMachine(TurnId turn_id, ModelRequest request, RetryPolicy retry_policy,
                         ToolLoopPolicy tool_policy)
    : turn_id_(turn_id), request_(std::make_shared<ModelRequest>(std::move(request))),
      retry_policy_(retry_policy), tool_policy_(tool_policy) {
  if (request_->response_tool) {
    answer_tool_ = request_->response_tool->name;
  }
}

MachinePhase TurnMachine::phase() const noexcept { return phase_; }

std::uint32_t TurnMachine::attempt_count() const noexcept { return attempt_count_; }

std::optional<MachineAction> TurnMachine::begin(const MachineTimePoint observed_at) {
  if (phase_ != MachinePhase::queued) {
    return std::nullopt;
  }
  return start_request(observed_at);
}

std::optional<TextDeltaEvent> TurnMachine::on_text_delta(std::string text) {
  if (phase_ != MachinePhase::awaiting_model && phase_ != MachinePhase::streaming) {
    return std::nullopt;
  }
  phase_ = MachinePhase::streaming;
  return TextDeltaEvent{.turn_id = turn_id_, .text = std::move(text)};
}

void TurnMachine::on_semantic_output() noexcept {
  if (phase_ == MachinePhase::awaiting_model || phase_ == MachinePhase::streaming) {
    phase_ = MachinePhase::streaming;
  }
}

std::optional<MachineAction> TurnMachine::on_model_completed(ModelResponse response) {
  if (phase_ != MachinePhase::awaiting_model && phase_ != MachinePhase::streaming) {
    return std::nullopt;
  }

  if (response.refusal) {
    return finish_error(correlate(Error{
        .category = ErrorCategory::refused,
        .message = "the model or its provider refused the request",
        .provider_detail = std::move(response.refusal->detail),
        .provider_message = std::move(response.refusal->message),
        .provider_request_id = std::move(response.provider_request_id),
    }));
  }
  drop_empty_text_blocks(response.content);
  // Checked before anything is parsed: a call cut short is rarely valid JSON, and
  // the parse error would hide the cause.
  if (auto cut =
          token_limit_message(response, answer_tool_, request_->sampling.max_tokens)) {
    return fail_response(ErrorCategory::resource_limit, std::move(*cut),
                         std::move(response.provider_request_id));
  }
  auto call_count = validate_response(response);
  if (!call_count) {
    auto error = std::move(call_count.error());
    error.provider_request_id = std::move(response.provider_request_id);
    return finish_error(correlate(std::move(error)));
  }
  if (!answer_tool_.empty()) {
    return typed_response(std::move(response), *call_count);
  }
  const auto at_round_limit =
      *call_count > 0 && tool_round_count_ >= tool_policy_.max_rounds;
  if (at_round_limit && tool_policy_.limit_policy == ToolRoundLimitPolicy::fail) {
    return fail_response(ErrorCategory::max_tool_rounds,
                         "model exceeded the configured tool-round limit",
                         std::move(response.provider_request_id));
  }
  if (!add_usage(response.usage)) {
    return fail_response(ErrorCategory::protocol,
                         "model usage counters overflow the turn total",
                         std::move(response.provider_request_id));
  }

  if (at_round_limit) {
    return complete_at_round_limit(std::move(response));
  }
  if (*call_count > 0) {
    return begin_tool_round(std::move(response));
  }
  return complete_turn(std::move(response));
}

std::optional<MachineAction> TurnMachine::on_attempt_failed(
    Error error, const MachineTimePoint observed_at,
    const std::optional<std::chrono::milliseconds> retry_after,
    const double jitter_sample) {
  if (phase_ != MachinePhase::awaiting_model && phase_ != MachinePhase::streaming) {
    return std::nullopt;
  }
  if (error.category == ErrorCategory::cancelled) {
    return cancel();
  }
  error = correlate(std::move(error));
  if (phase_ == MachinePhase::streaming || !error.retryable ||
      request_attempt_count_ >= retry_policy_.max_attempts) {
    return finish_error(std::move(error));
  }

  const auto delay =
      retry_delay(retry_policy_, request_attempt_count_, retry_after, jitter_sample);
  const auto deadline = saturating_deadline(observed_at, delay);
  if (deadline > retry_window_end_) {
    return finish_error(std::move(error));
  }
  phase_ = MachinePhase::retry_wait;
  state_data_.emplace<RetryWaitState>(deadline, std::move(error));
  return ScheduleRetryWake{.deadline = deadline};
}

std::optional<MachineAction>
TurnMachine::on_retry_wake(const MachineTimePoint observed_at) {
  if (phase_ != MachinePhase::retry_wait) {
    return std::nullopt;
  }
  auto* waiting = std::get_if<RetryWaitState>(&state_data_);
  if (waiting == nullptr || observed_at < waiting->deadline) {
    return std::nullopt;
  }
  if (observed_at > retry_window_end_) {
    auto last_error = std::move(waiting->last_error);
    return finish_error(std::move(last_error));
  }
  return issue_attempt();
}

std::optional<MachineAction>
TurnMachine::on_tool_result(ToolResultBlock result,
                            const MachineTimePoint observed_at) {
  if (phase_ != MachinePhase::awaiting_tool) {
    return std::nullopt;
  }
  auto* awaiting = std::get_if<AwaitingToolState>(&state_data_);
  if (awaiting == nullptr) {
    return std::nullopt;
  }
  const auto found =
      std::ranges::find(awaiting->calls, result.tool_call_id, &PendingToolCall::id);
  if (found == awaiting->calls.end() || found->result) {
    return std::nullopt;
  }
  const auto result_bytes = content_payload_bytes(result);
  if (!reserve_exchange_bytes(result_bytes)) {
    auto provider_request_id = std::move(awaiting->provider_request_id);
    return fail_response(ErrorCategory::resource_limit,
                         "tool results exceed the remaining Conversation byte limit",
                         std::move(provider_request_id));
  }

  found->result = std::move(result);
  ++awaiting->results_received;
  if (awaiting->results_received != awaiting->calls.size()) {
    return std::nullopt;
  }
  return finish_tool_round(*awaiting, observed_at);
}

MachineAction TurnMachine::finish_tool_round(AwaitingToolState& awaiting,
                                             const MachineTimePoint observed_at) {
  // A rejected answer turns its round into an ordinary one. At the round limit
  // there is no round left to spend on another attempt, and the caller asked for
  // an answer, so the turn fails whatever the limit policy says.
  if (awaiting.answer_candidate) {
    if (tool_round_count_ >= tool_policy_.max_rounds) {
      return fail_response(ErrorCategory::max_tool_rounds,
                           "model exceeded the configured tool-round limit without a "
                           "valid answer",
                           std::move(awaiting.provider_request_id));
    }
    ++tool_round_count_;
  }
  Message results{.role = Role::user};
  results.content.reserve(awaiting.calls.size());
  for (auto& call : awaiting.calls) {
    // results_received reaches calls.size() only after every optional is populated.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    results.content.emplace_back(std::move(call.result).value());
  }
  auto& request = mutable_request();
  request.messages.push_back(std::move(awaiting.assistant));
  request.messages.push_back(std::move(results));
  if (answer_tool_.empty() && tool_policy_.max_tool_calls &&
      tool_call_count_ >= *tool_policy_.max_tool_calls) {
    request.disable_tools = true;
  }
  return start_request(observed_at);
}

std::optional<MachineAction> TurnMachine::on_tool_failure(Error error) {
  if (phase_ != MachinePhase::awaiting_tool) {
    return std::nullopt;
  }
  const auto* awaiting = std::get_if<AwaitingToolState>(&state_data_);
  if (awaiting == nullptr) {
    return std::nullopt;
  }
  if (error.provider_request_id.empty()) {
    error.provider_request_id = awaiting->provider_request_id;
  }
  return finish_error(correlate(std::move(error)));
}

std::optional<MachineAction>
TurnMachine::on_answer_accepted(const std::string_view call_id) {
  if (phase_ != MachinePhase::awaiting_tool) {
    return std::nullopt;
  }
  auto* awaiting = std::get_if<AwaitingToolState>(&state_data_);
  if (awaiting == nullptr || !awaiting->answer_candidate) {
    return std::nullopt;
  }
  // A candidate round holds exactly one call.
  const auto& candidate = awaiting->calls.front();
  if (candidate.id != call_id || candidate.result) {
    return std::nullopt;
  }
  return complete_with_answer(*awaiting);
}

std::optional<MachineAction> TurnMachine::cancel() {
  if (phase_ == MachinePhase::terminal) {
    return std::nullopt;
  }
  phase_ = MachinePhase::terminal;
  state_data_.emplace<std::monostate>();
  request_.reset();
  return WorkerEvent{CancelledEvent{.turn_id = turn_id_}};
}

MachineAction TurnMachine::start_request(const MachineTimePoint observed_at) {
  retry_window_end_ = saturating_deadline(observed_at, retry_policy_.max_elapsed);
  request_attempt_count_ = 0;
  return issue_attempt();
}

MachineAction TurnMachine::issue_attempt() {
  ++attempt_count_;
  ++request_attempt_count_;
  phase_ = MachinePhase::awaiting_model;
  state_data_.emplace<std::monostate>();
  return IssueModelRequest{
      .turn_id = turn_id_,
      .request = request_,
  };
}

ModelRequest& TurnMachine::mutable_request() {
  // Copies only while an issued attempt still holds the snapshot; once every
  // attempt has released it, the request is mutated in place.
  if (request_.use_count() > 1) {
    request_ = std::make_shared<ModelRequest>(*request_);
  }
  return *request_;
}

MachineAction TurnMachine::typed_response(ModelResponse response,
                                          const std::size_t call_count) {
  if (call_count == 0) {
    return fail_response(ErrorCategory::protocol,
                         "model response did not call the response tool \"" +
                             answer_tool_ +
                             "\"; the server may not honor the required tool choice",
                         std::move(response.provider_request_id));
  }
  const auto answers =
      std::ranges::count_if(response.content, [this](const ContentBlock& block) {
        const auto* call = std::get_if<ToolCallBlock>(&block);
        return call != nullptr && call->name == answer_tool_;
      });
  const auto answer_candidate = answers == 1 && call_count == 1;
  // Only a lone answer can end the turn, so it is validated even at the round
  // limit; any other response there would need a round the turn cannot spend.
  if (!answer_candidate && tool_round_count_ >= tool_policy_.max_rounds) {
    return fail_response(ErrorCategory::max_tool_rounds,
                         "model exceeded the configured tool-round limit without a "
                         "valid answer",
                         std::move(response.provider_request_id));
  }
  if (!add_usage(response.usage)) {
    return fail_response(ErrorCategory::protocol,
                         "model usage counters overflow the turn total",
                         std::move(response.provider_request_id));
  }
  return begin_tool_round(std::move(response), answer_candidate);
}

MachineAction TurnMachine::begin_tool_round(ModelResponse response,
                                            const bool answer_candidate) {
  Message assistant{
      .role = Role::assistant,
      .content = std::move(response.content),
  };
  if (!reserve_exchange_bytes(message_payload_bytes(assistant))) {
    return fail_response(ErrorCategory::resource_limit,
                         "tool response exceeds the remaining Conversation byte limit",
                         std::move(response.provider_request_id));
  }
  if (!answer_candidate) {
    ++tool_round_count_;
  }
  const auto round = answer_candidate ? tool_round_count_ + 1 : tool_round_count_;

  AwaitingToolState awaiting{
      .provider_request_id = std::move(response.provider_request_id),
      .answer_candidate = answer_candidate,
  };
  PublishToolBatch batch{};
  const auto remaining = tool_policy_.max_exchange_bytes - exchange_payload_bytes_;
  std::uint32_t index = 0;
  for (const auto& block : assistant.content) {
    const auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      continue;
    }
    const auto role = (answer_tool_.empty() || call->name != answer_tool_)
                          ? ToolCallRole::tool
                          : (answer_candidate ? ToolCallRole::answer
                                              : ToolCallRole::misplaced_answer);
    ++(role == ToolCallRole::tool ? tool_call_count_ : answer_attempt_count_);
    dispatched_tool_ids_.push_back(call->id);
    awaiting.calls.push_back(PendingToolCall{.id = call->id});
    batch.calls.push_back(ToolCallEvent{
        .turn_id = turn_id_,
        .call = *call,
        .remaining_exchange_bytes = remaining,
        .round = round,
        .index = index,
        .role = role,
    });
    ++index;
  }
  awaiting.assistant = std::move(assistant);
  phase_ = MachinePhase::awaiting_tool;
  state_data_.emplace<AwaitingToolState>(std::move(awaiting));
  return batch;
}

// Nothing here dispatches, so no handler runs and host state stays in step with
// the committed history.
MachineAction TurnMachine::complete_at_round_limit(ModelResponse response) {
  std::vector<ToolCallBlock> unexecuted;
  std::vector<ContentBlock> text;
  std::size_t dropped_bytes = 0;
  for (auto& block : response.content) {
    if (auto* call = std::get_if<ToolCallBlock>(&block)) {
      dropped_bytes =
          saturating_payload_add(dropped_bytes, content_payload_bytes(*call));
      unexecuted.push_back(std::move(*call));
      continue;
    }
    text.push_back(std::move(block));
  }
  // The dropped calls go to the host rather than to a handler, but they are
  // reserved here just as the round they replace would have been, so the turn
  // costs the same either way and the queue can charge them nothing.
  if (!reserve_exchange_bytes(dropped_bytes)) {
    return fail_response(
        ErrorCategory::resource_limit,
        "unexecuted tool calls exceed the remaining Conversation byte limit",
        std::move(response.provider_request_id));
  }
  response.content = std::move(text);
  response.finish_reason = FinishReason::tool_round_limit;
  return complete_turn(std::move(response), std::move(unexecuted));
}

MachineAction TurnMachine::complete_turn(ModelResponse response,
                                         std::vector<ToolCallBlock> unexecuted) {
  Message assistant{
      .role = Role::assistant,
      .content = std::move(response.content),
  };
  if (!reserve_exchange_bytes(message_payload_bytes(assistant))) {
    return fail_response(ErrorCategory::resource_limit,
                         "completion exceeds the remaining Conversation byte limit",
                         std::move(response.provider_request_id));
  }
  return commit_transcript(std::move(assistant), response.finish_reason,
                           std::move(response.provider_request_id),
                           std::move(unexecuted), false);
}

// The committed message keeps the response's text and ends with the answer as a
// text block. A tool call committed without its result would make the history
// invalid on the next request of either dialect, and a result for it would leave
// the transcript ending on a user message. The text block is never larger than
// the call it replaces, which the round already reserved. Earlier rejected
// attempts are taken out of the transcript, so committed history never names the
// response tool.
MachineAction TurnMachine::complete_with_answer(AwaitingToolState& awaiting) {
  auto assistant = std::move(awaiting.assistant);
  auto& content = assistant.content;
  const auto call = std::ranges::find_if(content, [](const ContentBlock& block) {
    return std::holds_alternative<ToolCallBlock>(block);
  });
  auto answer = std::move(std::get<ToolCallBlock>(*call).arguments.text);
  content.erase(call);
  content.emplace_back(TextBlock{.text = std::move(answer)});
  strip_answer_attempts(mutable_request().messages, answer_tool_);
  return commit_transcript(std::move(assistant), FinishReason::completed,
                           std::move(awaiting.provider_request_id), {}, true);
}

MachineAction TurnMachine::commit_transcript(Message assistant,
                                             const FinishReason finish_reason,
                                             std::string provider_request_id,
                                             std::vector<ToolCallBlock> unexecuted,
                                             const bool answered) {
  auto& request = mutable_request();
  // Every committed message carries at least one block. A calls-only response at
  // the round limit leaves nothing to commit once its calls are dropped, so the
  // transcript ends with the previous round's tool results instead.
  if (!assistant.content.empty()) {
    request.messages.push_back(std::move(assistant));
  }
  auto transcript = std::move(request.messages);
  phase_ = MachinePhase::terminal;
  state_data_.emplace<std::monostate>();
  request_.reset();
  return WorkerEvent{CompletionEvent{
      .turn_id = turn_id_,
      .transcript = std::move(transcript),
      .finish_reason = finish_reason,
      .usage = usage_,
      .attempt_count = attempt_count_,
      .provider_request_id = std::move(provider_request_id),
      .tool_round_count = tool_round_count_,
      .tool_call_count = tool_call_count_,
      .unexecuted_tool_calls = std::move(unexecuted),
      .answered = answered,
      .answer_attempt_count = answer_attempt_count_,
  }};
}

MachineAction TurnMachine::finish_error(Error error) {
  phase_ = MachinePhase::terminal;
  state_data_.emplace<std::monostate>();
  request_.reset();
  return WorkerEvent{ErrorEvent{.turn_id = turn_id_, .error = std::move(error)}};
}

MachineAction TurnMachine::fail_response(const ErrorCategory category,
                                         std::string message,
                                         std::string provider_request_id) {
  return finish_error(correlate(Error{
      .category = category,
      .message = std::move(message),
      .provider_request_id = std::move(provider_request_id),
  }));
}

Result<std::size_t> TurnMachine::validate_response(ModelResponse& response) const {
  std::size_t call_count = 0;
  std::vector<std::string> response_ids;
  for (auto& block : response.content) {
    if (std::holds_alternative<TextBlock>(block)) {
      continue;
    }
    auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      return std::unexpected(Error{
          .category = ErrorCategory::protocol,
          .message = "assistant response contains a tool-result block",
      });
    }
    auto validated = validate_call(*call, response_ids, dispatched_tool_ids_,
                                   tool_policy_.max_argument_bytes);
    if (!validated) {
      return std::unexpected(std::move(validated.error()));
    }
    response_ids.push_back(call->id);
    ++call_count;
  }

  if (response.content.empty()) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message = "model response contained no content",
    });
  }

  // A server forcing a tool call may report a plain stop beside the call it
  // forced, so a typed turn takes calls with a normal finish as a tool response.
  const auto forced_tool_stop = !answer_tool_.empty() && call_count > 0 &&
                                response.finish_reason == FinishReason::completed;
  const auto declares_tools =
      response.finish_reason == FinishReason::tool_use || forced_tool_stop;
  if (declares_tools != (call_count > 0)) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message = "tool-use finish reason and tool-call content are inconsistent",
    });
  }
  return call_count;
}

bool TurnMachine::add_usage(const Usage& usage) noexcept {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  if (usage.input_tokens > maximum - usage_.input_tokens ||
      usage.output_tokens > maximum - usage_.output_tokens) {
    return false;
  }
  usage_.input_tokens += usage.input_tokens;
  usage_.output_tokens += usage.output_tokens;
  return true;
}

bool TurnMachine::reserve_exchange_bytes(const std::size_t bytes) noexcept {
  if (exchange_payload_bytes_ > tool_policy_.max_exchange_bytes ||
      bytes > tool_policy_.max_exchange_bytes - exchange_payload_bytes_) {
    return false;
  }
  exchange_payload_bytes_ += bytes;
  return true;
}

Error TurnMachine::correlate(Error error) const {
  error.retryable = is_retryable(error.category);
  error.turn_id = turn_id_;
  error.attempt = attempt_count_;
  return error;
}

} // namespace harnesscpp::detail
