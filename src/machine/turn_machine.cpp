#include "machine/turn_machine.hpp"

#include "kernel/json_text.hpp"
#include "kernel/retry.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <schemacpp/error.hpp>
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
//
// Arguments the model can correct do not fail the turn. They are returned as an error
// for it and replaced with `{}`, because every later request must hold an object here.
[[nodiscard]] Result<std::optional<Error>>
validate_call(ToolCallBlock& call, const std::vector<std::string>& response_ids,
              const std::vector<std::string>& dispatched_ids,
              const std::size_t max_argument_bytes) {
  const auto reject = [&call](Error error) {
    call.arguments.text = "{}";
    error.model_message = error.message;
    error.tool_stage = schemacpp::ErrorStage::arguments;
    return error;
  };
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
  // Canonicalization collapses repeated names. Reject ambiguity before a tool or
  // approval callback can see the surviving value.
  auto arguments = parse_json_object(
      call.arguments.text.empty() ? std::string_view{"{}"} : call.arguments.text,
      ErrorCategory::tool, "the arguments must be one JSON object",
      {.reject_duplicate_keys = true});
  if (!arguments) {
    return reject(std::move(arguments.error()));
  }
  // Arguments are spliced into later request bodies and into the conversation
  // document, whose whole text must stay within the parser's nesting bound.
  if (arguments->depth() > max_tool_argument_depth) {
    return reject(Error{
        .category = ErrorCategory::tool,
        .message = "the arguments nest arrays and objects too deeply",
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
  return std::nullopt;
}

// Why a response that reached its token limit is unusable, or nullopt when it is
// not: only plain text that answers an untyped turn survives the cut. The arguments
// of a call are not looked at, since text cut at the limit can still be valid JSON.
[[nodiscard]] std::optional<std::string>
token_limit_message(const ModelResponse& response, const bool typed,
                    const std::optional<std::uint32_t> max_tokens) {
  const auto cut_call =
      std::ranges::any_of(response.content, [](const ContentBlock& block) {
        return std::holds_alternative<ToolCallBlock>(block);
      });
  if (response.finish_reason != FinishReason::length ||
      (!cut_call && !typed && !response.content.empty())) {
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
  } else {
    message.append(typed ? "finishing the answer" : "producing any text or tool call");
  }
  if (response.content.empty() && !response.context_window_exceeded) {
    message.append("; reasoning tokens count toward the limit");
  }
  return message;
}

// An empty text block is representable on the wire - an Anthropic content block
// that opens and never receives a delta, for one - but nothing downstream can
// carry it: persistence rejects it and providers reject it on the next request.
// Dropping it here keeps the committed history encodable by construction. Each thinking
// block keeps its place among the blocks that remain.
void drop_empty_text_blocks(ModelResponse& response) {
  std::size_t out = 0;
  auto thinking = response.thinking.begin();
  const auto place_thinking = [&](const std::size_t position) {
    for (; thinking != response.thinking.end() && thinking->position == position;
         ++thinking) {
      thinking->position = out;
    }
  };
  for (std::size_t index = 0; index < response.content.size(); ++index) {
    place_thinking(index);
    auto& block = response.content[index];
    const auto* text = std::get_if<TextBlock>(&block);
    if (text == nullptr || !text->text.empty()) {
      if (out != index) {
        response.content[out] = std::move(block);
      }
      ++out;
    }
  }
  place_thinking(response.content.size());
  response.content.resize(out);
}

// Claude refuses a thinking block when something before it changed, and `{}` has
// replaced the arguments of each call that has an error. The blocks before the first
// such call stay valid.
void drop_thinking_after_replaced_call(
    ModelResponse& response, const std::vector<std::optional<Error>>& argument_errors) {
  std::size_t call = 0;
  for (std::size_t index = 0; index < response.content.size(); ++index) {
    if (std::holds_alternative<ToolCallBlock>(response.content[index]) &&
        argument_errors[call++]) {
      std::erase_if(response.thinking, [index](const ThinkingBlock& block) {
        return block.position > index;
      });
      return;
    }
  }
}

// Adds an assistant message that the turn sends back to the model, with the thinking
// that came with it.
void push_assistant(ModelRequest& request, Message assistant,
                    std::vector<ThinkingBlock> thinking) {
  if (!thinking.empty()) {
    request.thinking.push_back(
        {.message = request.messages.size(), .blocks = std::move(thinking)});
  }
  request.messages.push_back(std::move(assistant));
}

// Adds `count` to `total` unless the sum would overflow.
[[nodiscard]] bool add_tokens(std::uint64_t& total,
                              const std::uint64_t count) noexcept {
  if (count > std::numeric_limits<std::uint64_t>::max() - total) {
    return false;
  }
  total += count;
  return true;
}

// The text of a typed turn's reply that holds its answer: the last block, since Claude
// may write another before it.
[[nodiscard]] std::string_view answer_text(const ModelResponse& response) {
  const TextBlock* last = nullptr;
  for (const auto& block : response.content) {
    if (const auto* text = std::get_if<TextBlock>(&block)) {
      last = text;
    }
  }
  return last == nullptr ? std::string_view{} : last->text;
}

// A schema failure can stop either the answer or a strict tool call. Only the
// final block identifies what the model was writing when it stopped.
[[nodiscard]] bool stopped_in_strict_tool(const ModelRequest& request,
                                          const ModelResponse& response) {
  if (!request.tools || request.disable_tools || response.content.empty()) {
    return false;
  }
  const auto* call = std::get_if<ToolCallBlock>(&response.content.back());
  if (!call) {
    return false;
  }
  return std::ranges::any_of(*request.tools, [call](const auto& tool) {
    return tool.strict && tool.name == call->name;
  });
}

// The schema goes along because the model may never have seen it. Ollama, for one,
// enforces an answer format without showing it to the model.
[[nodiscard]] std::string correction(const std::string_view reason,
                                     const schemacpp::Json& schema) {
  std::string text{"That answer was rejected: "};
  text.append(reason);
  text.append(
      "\n\nReply with only the corrected JSON object, without any other text or a "
      "code fence. It must match this JSON Schema:\n");
  text.append(schema.text);
  return text;
}

} // namespace

TurnMachine::TurnMachine(TurnId turn_id, ModelRequest request, RetryPolicy retry_policy,
                         ToolLoopPolicy tool_policy)
    : turn_id_(turn_id), request_(std::make_shared<ModelRequest>(std::move(request))),
      retry_policy_(retry_policy), tool_policy_(tool_policy) {
  answer_format_ = request_->answer_format;
  if (answer_format_ && !answer_format_->beside_tools && request_->tools &&
      !request_->tools->empty()) {
    request_->answer_format.reset();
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

void TurnMachine::on_attempt_started(const MachineTimePoint observed_at) noexcept {
  if (request_attempt_count_ == 1) {
    retry_window_end_ = saturating_deadline(observed_at, retry_policy_.max_elapsed);
  }
}

std::optional<TextDeltaEvent> TurnMachine::on_text_delta(std::string text) {
  if (phase_ != MachinePhase::awaiting_model && phase_ != MachinePhase::streaming) {
    return std::nullopt;
  }
  phase_ = MachinePhase::streaming;
  if (answer_format_) {
    return std::nullopt;
  }
  return TextDeltaEvent{.turn_id = turn_id_, .text = std::move(text)};
}

void TurnMachine::on_semantic_output() noexcept {
  if (phase_ == MachinePhase::awaiting_model || phase_ == MachinePhase::streaming) {
    phase_ = MachinePhase::streaming;
  }
}

std::optional<MachineAction>
TurnMachine::on_model_completed(ModelResponse response,
                                const MachineTimePoint observed_at) {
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
  if (!add_usage(response.usage)) {
    return fail_response(ErrorCategory::protocol,
                         "model usage counters overflow the turn total",
                         std::move(response.provider_request_id));
  }
  if (response.schema_enforcement_failed) {
    if (!answer_format_) {
      // Text of this response may have reached the host, so it is not asked for again.
      return finish_error(correlate(Error{
          .category = ErrorCategory::protocol,
          .message = "the model's output did not match a tool's strict schema",
          .provider_detail = "anthropic:schema_enforcement_failed",
          .provider_message = std::move(response.schema_enforcement_message),
          .provider_request_id = std::move(response.provider_request_id),
      }));
    }
    // Nothing the response holds can be sent back.
    if (!answer_deferred() && !stopped_in_strict_tool(*request_, response)) {
      ++answer_attempt_count_;
    }
    return spend_round()
               ? start_request(observed_at)
               : fail_without_answer(std::move(response.provider_request_id),
                                     "anthropic:schema_enforcement_failed",
                                     std::move(response.schema_enforcement_message));
  }
  drop_empty_text_blocks(response);
  // Checked before anything is parsed: a call cut short is rarely valid JSON, and
  // the parse error would hide the cause.
  if (auto cut = token_limit_message(response, request_->answer_format != nullptr,
                                     request_->sampling.max_tokens)) {
    return fail_response(ErrorCategory::resource_limit, std::move(*cut),
                         std::move(response.provider_request_id));
  }
  auto argument_errors = validate_response(response);
  if (!argument_errors) {
    auto error = std::move(argument_errors.error());
    error.provider_request_id = std::move(response.provider_request_id);
    return finish_error(correlate(std::move(error)));
  }
  if (!argument_errors->empty()) {
    if (spend_round()) {
      return begin_tool_round(std::move(response), std::move(*argument_errors));
    }
    if (answer_format_) {
      return fail_without_answer(std::move(response.provider_request_id));
    }
    if (tool_policy_.limit_policy == ToolRoundLimitPolicy::fail) {
      return fail_response(ErrorCategory::max_tool_rounds,
                           "model exceeded the configured tool-round limit",
                           std::move(response.provider_request_id));
    }
    // Never hand fabricated `{}` arguments to the host in unexecuted_tool_calls.
    for (auto& argument_error : *argument_errors) {
      if (argument_error) {
        Error error{
            .category = ErrorCategory::protocol,
            .message = std::move(argument_error->message),
            .provider_request_id = std::move(response.provider_request_id),
            .json_location = argument_error->json_location,
        };
        return finish_error(correlate(std::move(error)));
      }
    }
    return complete_at_round_limit(std::move(response));
  }
  if (!answer_format_) {
    return complete_turn(std::move(response));
  }
  if (answer_deferred()) {
    // The model has what it needs from its tools. Its reply is dropped, because a wrong
    // sentence in it would be copied into the answer.
    offer_answer_format();
    return start_request(observed_at);
  }
  return begin_answer(std::move(response), observed_at);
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
  return ScheduleRetryWake{.deadline = deadline, .window_end = retry_window_end_};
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
  Message results{.role = Role::user};
  results.content.reserve(awaiting.calls.size());
  for (auto& call : awaiting.calls) {
    // results_received reaches calls.size() only after every optional is populated.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    results.content.emplace_back(std::move(call.result).value());
  }
  auto& request = mutable_request();
  push_assistant(request, std::move(awaiting.assistant), std::move(awaiting.thinking));
  request.messages.push_back(std::move(results));
  const bool call_limit_reached =
      tool_policy_.max_tool_calls && tool_call_count_ >= *tool_policy_.max_tool_calls;
  if (answer_deferred() &&
      (call_limit_reached || tool_round_count_ >= tool_policy_.max_rounds)) {
    offer_answer_format();
  } else if (call_limit_reached) {
    request.disable_tools = true;
  }
  return start_request(observed_at);
}

std::optional<MachineAction>
TurnMachine::on_answer_verdict(std::optional<std::string> rejection,
                               const MachineTimePoint observed_at) {
  auto* awaiting = std::get_if<AwaitingAnswerState>(&state_data_);
  if (awaiting == nullptr) {
    return std::nullopt;
  }
  auto response = std::move(awaiting->response);
  if (rejection) {
    return reject_answer(std::move(response), *rejection, observed_at);
  }
  release_held_thinking();
  auto& messages = mutable_request().messages;
  for (const auto index : rejected_answers_ | std::views::reverse) {
    const auto rejected = messages.begin() + static_cast<std::ptrdiff_t>(index);
    const auto erased_bytes = saturating_payload_add(
        message_payload_bytes(*rejected), message_payload_bytes(*(rejected + 1)));
    exchange_payload_bytes_ -= std::min(exchange_payload_bytes_, erased_bytes);
    messages.erase(rejected, rejected + 2);
  }
  rejected_answers_.clear();
  response.content = {TextBlock{.text = awaiting->answer.text}};
  response.finish_reason = FinishReason::completed;
  return complete_turn(std::move(response), {}, std::move(awaiting->answer));
}

std::optional<MachineAction> TurnMachine::on_host_failure(Error error) {
  const std::string* provider_request_id = nullptr;
  if (const auto* tools = std::get_if<AwaitingToolState>(&state_data_)) {
    provider_request_id = &tools->provider_request_id;
  } else if (const auto* answer = std::get_if<AwaitingAnswerState>(&state_data_)) {
    provider_request_id = &answer->response.provider_request_id;
  } else {
    return std::nullopt;
  }
  if (error.provider_request_id.empty()) {
    error.provider_request_id = *provider_request_id;
  }
  return finish_error(correlate(std::move(error)));
}

std::optional<MachineAction> TurnMachine::cancel() {
  if (phase_ == MachinePhase::terminal) {
    return std::nullopt;
  }
  phase_ = MachinePhase::terminal;
  state_data_.emplace<std::monostate>();
  held_thinking_bytes_ = 0;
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

bool TurnMachine::answer_deferred() const noexcept {
  return answer_format_ && !request_->answer_format;
}

void TurnMachine::offer_answer_format() {
  auto& request = mutable_request();
  request.answer_format = answer_format_;
  request.tools.reset();
}

MachineAction TurnMachine::repeat_request(std::string provider_request_id,
                                          const MachineTimePoint observed_at) {
  ++answer_attempt_count_;
  return spend_round() ? start_request(observed_at)
                       : fail_without_answer(std::move(provider_request_id));
}

MachineAction TurnMachine::begin_answer(ModelResponse response,
                                        const MachineTimePoint observed_at) {
  if (response.content.empty()) {
    // Providers refuse a message without content, so it cannot be corrected.
    return repeat_request(std::move(response.provider_request_id), observed_at);
  }
  ++answer_attempt_count_;
  auto parsed = parse_json_object(answer_text(response), ErrorCategory::protocol,
                                  "the reply is not one JSON object",
                                  {.reject_duplicate_keys = true});
  if (!parsed) {
    return reject_answer(std::move(response), parsed.error().message, observed_at);
  }
  auto answer = parsed->to_json();
  phase_ = MachinePhase::awaiting_answer;
  state_data_.emplace<AwaitingAnswerState>(std::move(response), answer);
  return PublishAnswer{{.turn_id = turn_id_, .answer = std::move(answer)}};
}

MachineAction TurnMachine::reject_answer(ModelResponse response,
                                         const std::string_view reason,
                                         const MachineTimePoint observed_at) {
  if (!spend_round()) {
    return fail_without_answer(std::move(response.provider_request_id));
  }
  Message answer{.role = Role::assistant, .content = std::move(response.content)};
  Message request{
      .role = Role::user,
      .content = {TextBlock{.text = correction(reason, answer_format_->schema)}},
  };
  const auto exchange_bytes = saturating_payload_add(message_payload_bytes(answer),
                                                     message_payload_bytes(request));
  const auto thinking_bytes = thinking_payload_bytes(response.thinking);
  if (!reserve_thinking_bytes(thinking_bytes) ||
      !reserve_exchange_bytes(exchange_bytes)) {
    return fail_response(
        ErrorCategory::resource_limit,
        "rejected answer exceeds the remaining Conversation byte limit",
        std::move(response.provider_request_id));
  }
  auto& pending = mutable_request();
  rejected_answers_.push_back(pending.messages.size());
  push_assistant(pending, std::move(answer), std::move(response.thinking));
  pending.messages.push_back(std::move(request));
  return start_request(observed_at);
}

// ToolRoundLimitPolicy::complete does not apply: the caller asked for an answer, and
// there is none.
MachineAction TurnMachine::fail_without_answer(std::string provider_request_id,
                                               std::string provider_detail,
                                               std::string provider_message) {
  return finish_error(correlate(Error{
      .category = ErrorCategory::max_tool_rounds,
      .message = "model exceeded the configured tool-round limit without a "
                 "valid answer",
      .provider_detail = std::move(provider_detail),
      .provider_message = std::move(provider_message),
      .provider_request_id = std::move(provider_request_id),
  }));
}

MachineAction
TurnMachine::begin_tool_round(ModelResponse response,
                              std::vector<std::optional<Error>> argument_errors) {
  drop_thinking_after_replaced_call(response, argument_errors);
  Message assistant{
      .role = Role::assistant,
      .content = std::move(response.content),
  };
  const auto assistant_bytes = message_payload_bytes(assistant);
  const auto thinking_bytes = thinking_payload_bytes(response.thinking);
  if (!reserve_thinking_bytes(thinking_bytes) ||
      !reserve_exchange_bytes(assistant_bytes)) {
    return fail_response(ErrorCategory::resource_limit,
                         "tool response exceeds the remaining Conversation byte limit",
                         std::move(response.provider_request_id));
  }

  AwaitingToolState awaiting{
      .thinking = std::move(response.thinking),
      .provider_request_id = std::move(response.provider_request_id),
  };
  PublishToolBatch batch{};
  const auto remaining = tool_policy_.max_exchange_bytes - exchange_payload_bytes_;
  std::uint32_t index = 0;
  for (const auto& block : assistant.content) {
    const auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      continue;
    }
    ++tool_call_count_;
    dispatched_tool_ids_.push_back(call->id);
    awaiting.calls.push_back(PendingToolCall{.id = call->id});
    batch.calls.push_back(ToolCallEvent{
        .turn_id = turn_id_,
        .call = *call,
        .argument_error = std::move(argument_errors[index]),
        .remaining_exchange_bytes = remaining,
        .round = tool_round_count_,
        .index = index,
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
  release_held_thinking();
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
                                         std::vector<ToolCallBlock> unexecuted,
                                         std::optional<schemacpp::Json> answer) {
  release_held_thinking();
  Message assistant{
      .role = Role::assistant,
      .content = std::move(response.content),
  };
  if (!reserve_exchange_bytes(message_payload_bytes(assistant))) {
    return fail_response(ErrorCategory::resource_limit,
                         "completion exceeds the remaining Conversation byte limit",
                         std::move(response.provider_request_id));
  }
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
      .finish_reason = response.finish_reason,
      .usage = usage_,
      .attempt_count = attempt_count_,
      .provider_request_id = std::move(response.provider_request_id),
      .tool_round_count = tool_round_count_,
      .tool_call_count = tool_call_count_,
      .unexecuted_tool_calls = std::move(unexecuted),
      .answer_attempt_count = answer_attempt_count_,
      .structured = std::move(answer),
  }};
}

MachineAction TurnMachine::finish_error(Error error) {
  phase_ = MachinePhase::terminal;
  state_data_.emplace<std::monostate>();
  held_thinking_bytes_ = 0;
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

Result<std::vector<std::optional<Error>>>
TurnMachine::validate_response(ModelResponse& response) const {
  std::vector<std::optional<Error>> argument_errors;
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
    // Some compatible servers finish calls with `stop`. An unrecognized reason
    // can signal failure even when all the arguments arrived intact.
    if (response.finish_reason != FinishReason::tool_use &&
        response.finish_reason != FinishReason::completed) {
      return std::unexpected(Error{
          .category = ErrorCategory::protocol,
          .message = "model returned tool calls without a successful finish reason",
      });
    }
    auto validated = validate_call(*call, response_ids, dispatched_tool_ids_,
                                   tool_policy_.max_argument_bytes);
    if (!validated) {
      return std::unexpected(std::move(validated.error()));
    }
    response_ids.push_back(call->id);
    argument_errors.push_back(std::move(*validated));
  }

  // A typed turn asks again instead.
  if (response.content.empty() && !answer_format_) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message = "model response contained no content",
    });
  }

  if (argument_errors.empty() && response.finish_reason == FinishReason::tool_use) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message = "model finished with tool_use without calling any tools",
    });
  }
  const bool tools_offered = request_->tools && !request_->tools->empty();
  // A server that ignores `tool_choice: none` after the per-turn call budget is
  // spent is caught by TurnRoute's call-limit backstop so the turn can recover
  // (see Config::max_tool_calls_per_turn). Any other request without available
  // tools rejects tool calls as a protocol error so TurnRoute never runs
  // handlers that were not offered.
  const bool call_limit_backstop =
      tool_policy_.max_tool_calls && tool_call_count_ >= *tool_policy_.max_tool_calls;
  if (!argument_errors.empty() &&
      (!tools_offered || (request_->disable_tools && !call_limit_backstop))) {
    return std::unexpected(Error{
        .category = ErrorCategory::protocol,
        .message = "model returned tool calls when no tools were available",
    });
  }
  return argument_errors;
}

bool TurnMachine::spend_round() noexcept {
  if (tool_round_count_ >= tool_policy_.max_rounds) {
    return false;
  }
  ++tool_round_count_;
  return true;
}

bool TurnMachine::add_usage(const Usage& usage) noexcept {
  Usage next = usage_;
  if (!add_tokens(next.input_tokens, usage.input_tokens) ||
      !add_tokens(next.output_tokens, usage.output_tokens) ||
      !add_tokens(next.cached_input_tokens, usage.cached_input_tokens) ||
      !add_tokens(next.cache_write_input_tokens, usage.cache_write_input_tokens)) {
    return false;
  }
  usage_ = next;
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

bool TurnMachine::reserve_thinking_bytes(const std::size_t bytes) noexcept {
  if (held_thinking_bytes_ > tool_policy_.max_exchange_bytes ||
      bytes > tool_policy_.max_exchange_bytes - held_thinking_bytes_) {
    return false;
  }
  held_thinking_bytes_ += bytes;
  return true;
}

void TurnMachine::release_held_thinking() {
  held_thinking_bytes_ = 0;
  if (request_ && !request_->thinking.empty()) {
    mutable_request().thinking.clear();
  }
}

Error TurnMachine::correlate(Error error) const {
  error.retryable = is_retryable(error.category);
  error.turn_id = turn_id_;
  error.attempt = attempt_count_;
  return error;
}

} // namespace harnesscpp::detail
