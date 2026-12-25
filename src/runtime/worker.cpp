#include "runtime/worker.hpp"

#include "kernel/retry.hpp"
#include "kernel/sse.hpp"
#include "runtime/config.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp::detail {
namespace {

[[nodiscard]] Error worker_error(const ErrorCategory category, std::string message,
                                 const TurnId turn_id,
                                 const std::uint32_t attempt = 0) {
  return Error{
      .category = category,
      .attempt = attempt,
      .message = std::move(message),
      .turn_id = turn_id,
  };
}

[[nodiscard]] WorkerEvent bound_terminal_event(WorkerEvent event) {
  if (event_payload_bytes(event) <= terminal_event_reserve) {
    return event;
  }
  if (auto* error = std::get_if<ErrorEvent>(&event)) {
    error->error.message = "turn failed; diagnostic exceeded the event buffer";
    error->error.provider_detail.clear();
    error->error.provider_message.clear();
    error->error.provider_request_id.clear();
    return event;
  }
  if (auto* completion = std::get_if<CompletionEvent>(&event)) {
    // A completion is charged only its correlation id, because the transcript
    // is already reserved against the Conversation budget. Transport policy caps a
    // real identifier well under the reserve, so dropping one that still
    // overruns it keeps the completion itself deliverable.
    completion->provider_request_id.clear();
  }
  return event;
}

constexpr std::size_t shortest_substring_secret = 8;

[[nodiscard]] constexpr bool is_ascii_alnum(const char character) noexcept {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9');
}

[[nodiscard]] bool contains_secret(const std::string_view text,
                                   const std::string_view secret) noexcept {
  return !secret.empty() && text.find(secret) != std::string_view::npos;
}

// The bytes of the UTF-8 character that starts `text`, or none of them when its
// first byte starts no valid character.
[[nodiscard]] std::string_view first_character(const std::string_view text) noexcept {
  for (std::size_t length = 1; length <= 4; ++length) {
    const auto candidate = text.substr(0, length);
    if (schemacpp::is_valid_utf8(candidate)) {
      return candidate;
    }
  }
  return {};
}

// U+0000 to U+001F, U+007F, and the C1 range U+0080 to U+009F.
[[nodiscard]] bool is_control(const std::string_view character) noexcept {
  if (character.empty()) {
    return false;
  }
  const auto lead = static_cast<unsigned char>(character.front());
  return lead < 0x20U || lead == 0x7FU ||
         (character.size() >= 2 && lead == 0xC2U &&
          static_cast<unsigned char>(character[1]) < 0xA0U);
}

// Provider text without invalid UTF-8, without control characters, which a terminal
// may act on, and without surrounding spaces. A line break or tab becomes a space, so
// the words around it stay apart.
[[nodiscard]] std::string clean_text(std::string_view text) {
  std::string clean;
  clean.reserve(text.size());
  while (!text.empty()) {
    const auto character = first_character(text);
    if (character == "\n" || character == "\r" || character == "\t") {
      clean.push_back(' ');
    } else if (!character.empty() && !is_control(character)) {
      clean.append(character);
    }
    text.remove_prefix(std::max<std::size_t>(character.size(), 1));
  }
  const auto last = clean.find_last_not_of(' ');
  if (last == std::string::npos) {
    clean.clear();
    return clean;
  }
  clean.erase(last + 1);
  clean.erase(0, clean.find_first_not_of(' '));
  return clean;
}

// Replaces occurrences of `secret` in prose. Secrets shorter than 8 bytes only match
// on non-alphanumeric token boundaries so a local placeholder such as "x" leaves
// ordinary words intact while short real tokens such as "sk-123" are still redacted.
[[nodiscard]] std::string replace_secret(const std::string_view text,
                                         const std::string_view secret) {
  if (secret.empty()) {
    return std::string{text};
  }
  const bool require_boundaries = secret.size() < shortest_substring_secret;
  std::string redacted;
  redacted.reserve(text.size());
  std::size_t cursor = 0;
  std::size_t search_from = 0;
  for (auto found = text.find(secret, search_from); found != std::string_view::npos;
       found = text.find(secret, search_from)) {
    const auto after = found + secret.size();
    const bool blocked_before =
        require_boundaries && found > 0 && is_ascii_alnum(text[found - 1]);
    const bool blocked_after =
        require_boundaries && after < text.size() && is_ascii_alnum(text[after]);
    if (blocked_before || blocked_after) {
      search_from = found + 1;
      continue;
    }
    redacted.append(text.substr(cursor, found - cursor)).append("[redacted]");
    cursor = after;
    search_from = after;
  }
  redacted.append(text.substr(cursor));
  return redacted;
}

[[nodiscard]] std::string truncate_text(std::string text, const std::size_t maximum) {
  if (text.size() > maximum) {
    auto end = maximum;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
      --end;
    }
    text.resize(end);
  }
  return text;
}

// The order of the three steps on the provider's message matters. Cleaning can join
// the halves of a key, so the key is searched for afterwards; a cut can split a key,
// so the text is cut last.
void redact_error(Error& error, const std::string_view key) {
  error.message = replace_secret(error.message, key);
  error.provider_message =
      truncate_text(replace_secret(clean_text(error.provider_message), key),
                    maximum_provider_message_bytes);
  if (contains_secret(error.provider_detail, key)) {
    error.provider_detail.clear();
  }
  if (contains_secret(error.provider_request_id, key)) {
    error.provider_request_id.clear();
  }
}

[[nodiscard]] std::optional<Error>
observed_refusal(ModelResponse& response, const std::string_view fallback_request_id) {
  if (!response.refusal) {
    return std::nullopt;
  }
  auto request_id = std::move(response.provider_request_id);
  if (request_id.empty()) {
    request_id = fallback_request_id;
  }
  return Error{
      .category = ErrorCategory::refused,
      .message = "the model or its provider refused the request",
      .provider_detail = std::move(response.refusal->detail),
      .provider_message = std::move(response.refusal->message),
      .provider_request_id = std::move(request_id),
  };
}

} // namespace

WorkerActor::WorkerActor(Config config, std::shared_ptr<const ProviderAdapter> provider,
                         std::shared_ptr<Transport> transport,
                         std::shared_ptr<CommandQueue> commands,
                         std::shared_ptr<EventQueue> events,
                         const std::uint64_t retry_jitter_seed)
    : config_(std::move(config)), provider_(std::move(provider)),
      transport_(std::move(transport)), commands_(std::move(commands)),
      events_(std::move(events)), retry_jitter_seed_(retry_jitter_seed) {}

struct WorkerActor::AttemptState {
  explicit AttemptState(const ResourceLimits& limits)
      : parser(limits.max_sse_event_bytes),
        decode{.max_tool_arguments_bytes = limits.max_tool_arguments_bytes} {}

  SseParser parser;
  ProviderDecodeState decode{};
  std::optional<ModelResponse> completed{};
  // Both sinks live for the whole attempt and are cleared, never reallocated,
  // per chunk and per event, so the streaming path allocates once instead of
  // once per received event.
  std::vector<SseEvent> sse_events{};
  std::vector<ProviderEvent> provider_events{};
};

void WorkerActor::run(const std::stop_token& stopped) noexcept {
  // A wait on the command queue sees a stop request by itself; one on the network
  // has to be woken.
  const std::stop_callback wake_transport{stopped, [this] { transport_->wake(); }};
  while (!stopped.stop_requested()) {
    if (pending_.empty()) {
      auto command = commands_->wait_pop(stopped);
      if (!command) {
        return;
      }
      accept_command(std::move(*command));
    }
    while (auto command = commands_->try_pop()) {
      accept_command(std::move(*command));
    }
    if (pending_.empty()) {
      continue;
    }
    auto command = std::move(pending_.front());
    pending_.pop_front();
    const auto turn_id = command.turn_id;
    try {
      process_turn(std::move(command), stopped);
    } catch (...) {
      publish_unhandled_failure(turn_id);
    }
  }
}

void WorkerActor::accept_command(WorkerCommand command) {
  if (auto* send = std::get_if<SendTurnCommand>(&command)) {
    pending_.push_back(std::move(*send));
    return;
  }
  if (std::holds_alternative<ToolResultCommand>(command) ||
      std::holds_alternative<AnswerVerdictCommand>(command)) {
    // A tool result or answer verdict is meaningful only while its turn owns
    // the serialized worker slot. One arriving after terminal cancellation is
    // stale.
    return;
  }
  const auto turn_id = std::get<CancelTurnCommand>(command).turn_id;
  const auto found = std::ranges::find(pending_, turn_id, &SendTurnCommand::turn_id);
  if (found != pending_.end()) {
    pending_.erase(found);
    publish_terminal_event(CancelledEvent{.turn_id = turn_id});
  }
}

void WorkerActor::process_turn(SendTurnCommand&& command,
                               const std::stop_token& stopped) {
  TurnMachine machine{
      command.turn_id,
      std::move(command.request),
      config_.retry,
      ToolLoopPolicy{
          .max_rounds = config_.max_tool_rounds,
          .max_tool_calls = config_.max_tool_calls_per_turn,
          .max_argument_bytes = config_.limits.max_tool_arguments_bytes,
          .max_exchange_bytes = command.max_exchange_bytes,
          .limit_policy = config_.tool_round_limit,
      },
  };
  auto action = command.cancelled->load(std::memory_order_acquire)
                    ? machine.cancel()
                    : machine.begin(std::chrono::steady_clock::now());

  while (!stopped.stop_requested()) {
    if (!action) {
      if (machine.phase() == MachinePhase::awaiting_tool ||
          machine.phase() == MachinePhase::awaiting_answer) {
        action = wait_for_host(machine, command, stopped);
        continue;
      }
      assert(machine.phase() == MachinePhase::terminal);
      if (machine.phase() != MachinePhase::terminal) {
        publish_unhandled_failure(command.turn_id);
      }
      return;
    }
    if (auto* issue = std::get_if<IssueModelRequest>(&*action)) {
      action =
          command.cancelled->load(std::memory_order_acquire)
              ? machine.cancel()
              : perform_attempt(machine, std::move(*issue), command.cancelled, stopped);
    } else if (const auto* wake = std::get_if<ScheduleRetryWake>(&*action)) {
      action = wait_for_retry(machine, *wake, command.cancelled, stopped);
    } else if (auto* batch = std::get_if<PublishToolBatch>(&*action)) {
      if (events_->push_batch(std::move(batch->calls), streamed_event_limit())) {
        action.reset();
      } else {
        action = machine.on_host_failure(worker_error(
            ErrorCategory::resource_limit,
            "tool-call batch exceeds the configured queue limit", command.turn_id));
      }
    } else if (auto* answer = std::get_if<PublishAnswer>(&*action)) {
      if (events_->push(std::move(answer->candidate), streamed_event_limit())) {
        action.reset();
      } else {
        action = machine.on_host_failure(worker_error(
            ErrorCategory::resource_limit,
            "the answer exceeds the configured queue limit", command.turn_id));
      }
    } else {
      publish_terminal_event(std::move(std::get<WorkerEvent>(*action)));
      return;
    }
  }
}

// Records a failed attempt on the machine: fills in the turn and attempt numbers, and
// draws this attempt's retry jitter.
std::optional<MachineAction>
WorkerActor::failed_attempt(TurnMachine& machine, Error error, const TurnId turn_id) {
  const auto attempt = machine.attempt_count();
  const auto retry_after = error.retry_after;
  if (!error.turn_id) {
    error.turn_id = turn_id;
  }
  if (error.attempt == 0) {
    error.attempt = attempt;
  }
  return machine.on_attempt_failed(
      std::move(error), std::chrono::steady_clock::now(), retry_after,
      retry_jitter_sample(retry_jitter_seed_, turn_id, attempt));
}

// Takes the issued command by value because it holds the only request snapshot
// outside the machine. Everything after encoding reads the TransportRequest, so
// the snapshot is dropped at once: the machine is then its sole owner and a
// completion moves the transcript out instead of copying it.
std::optional<MachineAction>
WorkerActor::perform_attempt(TurnMachine& machine, IssueModelRequest issue,
                             const std::shared_ptr<std::atomic<bool>>& cancelled,
                             const std::stop_token& stopped) {
  auto request = provider_->make_request(config_, *issue.request);
  issue.request.reset();
  if (!request) {
    return failed_attempt(machine, std::move(request.error()), issue.turn_id);
  }

  AttemptState state{config_.limits};
  BodyChunkSink body_sink{
      [this, &machine, &state](const std::string_view chunk) -> Status {
        state.sse_events.clear();
        if (auto status = state.parser.push(chunk, state.sse_events); !status) {
          return status;
        }
        return consume_sse_events(machine, state);
      }};

  auto result = transport_->perform(*request, stopped, *cancelled, body_sink);
  if (!result) {
    auto error = std::move(result.error());
    if (error.category != ErrorCategory::cancelled) {
      auto& partial = state.completed ? *state.completed : state.decode.response;
      if (auto refusal = observed_refusal(partial, error.provider_request_id)) {
        error = std::move(*refusal);
      }
    }
    return failed_attempt(machine, std::move(error), issue.turn_id);
  }
  auto response = finish_stream(machine, state);
  if (!response) {
    auto error = std::move(response.error());
    if (error.category != ErrorCategory::cancelled) {
      auto& partial = state.completed ? *state.completed : state.decode.response;
      if (auto refusal = observed_refusal(partial, result->provider_request_id)) {
        error = std::move(*refusal);
      }
    }
    return failed_attempt(machine, std::move(error), issue.turn_id);
  }
  if (response->provider_request_id.empty()) {
    response->provider_request_id = result->provider_request_id;
  }
  return machine.on_model_completed(std::move(*response),
                                    std::chrono::steady_clock::now());
}

Status WorkerActor::consume_sse_events(TurnMachine& machine, AttemptState& state) {
  for (const auto& event : state.sse_events) {
    state.provider_events.clear();
    if (auto status = provider_->parse_stream_event(
            event.name, event.data, state.decode, state.provider_events);
        !status) {
      return status;
    }
    auto status = publish_stream_events(machine, state.provider_events, state.completed,
                                        state.decode.semantic_output_consumed);
    if (!status) {
      return status;
    }
  }
  return {};
}

Result<ModelResponse> WorkerActor::finish_stream(TurnMachine& machine,
                                                 AttemptState& state) {
  state.sse_events.clear();
  if (auto status = state.parser.finish(state.sse_events); !status) {
    return std::unexpected(std::move(status.error()));
  }
  if (auto status = consume_sse_events(machine, state); !status) {
    return std::unexpected(std::move(status.error()));
  }
  if (!state.completed) {
    return std::unexpected(
        worker_error(ErrorCategory::protocol,
                     "provider stream ended without a completion event", TurnId{}));
  }
  return std::move(*state.completed);
}

std::optional<MachineAction>
WorkerActor::wait_for_retry(TurnMachine& machine, const ScheduleRetryWake& wake,
                            const std::shared_ptr<std::atomic<bool>>& cancelled,
                            const std::stop_token& stopped) {
  while (!stopped.stop_requested() && !cancelled->load(std::memory_order_acquire)) {
    if (auto command = commands_->wait_pop_until(stopped, wake.deadline)) {
      accept_command(std::move(*command));
      continue;
    }
    if (stopped.stop_requested() || cancelled->load(std::memory_order_acquire)) {
      break;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= wake.deadline) {
      return machine.on_retry_wake(now);
    }
  }
  return machine.cancel();
}

std::optional<MachineAction>
WorkerActor::wait_for_host(TurnMachine& machine, const SendTurnCommand& turn,
                           const std::stop_token& stopped) {
  while (!stopped.stop_requested()) {
    if (turn.cancelled->load(std::memory_order_acquire)) {
      return machine.cancel();
    }
    auto command = commands_->wait_pop(stopped);
    if (!command) {
      break;
    }
    if (auto* result = std::get_if<ToolResultCommand>(&*command);
        result != nullptr && result->turn_id == turn.turn_id) {
      return result->result
                 ? machine.on_tool_result(std::move(*result->result),
                                          std::chrono::steady_clock::now())
                 : machine.on_host_failure(std::move(result->result.error()));
    }
    if (auto* verdict = std::get_if<AnswerVerdictCommand>(&*command);
        verdict != nullptr && verdict->turn_id == turn.turn_id) {
      return machine.on_answer_verdict(std::move(verdict->rejection),
                                       std::chrono::steady_clock::now());
    }
    if (const auto* cancel = std::get_if<CancelTurnCommand>(&*command);
        cancel != nullptr && cancel->turn_id == turn.turn_id) {
      return machine.cancel();
    }
    accept_command(std::move(*command));
  }
  return machine.cancel();
}

// Provider events and machine transitions are consumed exactly once, so both
// take ownership of their payloads and streamed text moves through to the event
// queue. The event sink is the attempt's, so its elements are moved from and
// the vector is reused.
Status
WorkerActor::publish_stream_events(TurnMachine& machine,
                                   std::vector<ProviderEvent>& provider_events,
                                   std::optional<ModelResponse>& completed_response,
                                   const bool semantic_output_consumed) {
  if (semantic_output_consumed && machine.phase() == MachinePhase::awaiting_model) {
    machine.on_semantic_output();
  }
  for (auto& event : provider_events) {
    if (auto* text = std::get_if<ProviderTextDelta>(&event)) {
      if (auto delta = machine.on_text_delta(std::move(text->text))) {
        if (auto status =
                publish_text_delta(std::move(*delta), machine.attempt_count());
            !status) {
          return status;
        }
      }
    } else if (auto* completed = std::get_if<ProviderCompleted>(&event)) {
      if (completed_response) {
        return std::unexpected(
            worker_error(ErrorCategory::protocol,
                         "provider stream emitted more than one completion", TurnId{}));
      }
      completed_response = std::move(completed->response);
    }
  }
  return {};
}

Status WorkerActor::publish_text_delta(TextDeltaEvent delta,
                                       const std::uint32_t attempt) {
  // The rejection path below reads only the scalar correlation fields, so
  // handing the text to the queue costs nothing on failure.
  if (!events_->push(std::move(delta), streamed_event_limit())) {
    return std::unexpected(worker_error(ErrorCategory::resource_limit,
                                        "turn events exceed the configured queue limit",
                                        delta.turn_id, attempt));
  }
  return {};
}

// Every turn ends here, so this is the one place that keeps the API key out of what
// the host receives, whether the turn completed, an attempt failed, or the machine
// rejected a response.
//
// Terminal publications always fit: the queue keeps a per-turn reserve that no
// streamed payload may consume, and bound_terminal_event trims whatever the
// worker hands it to that reserve.
void WorkerActor::publish_terminal_event(WorkerEvent event) {
  // A server reads the key from a header, which drops the spaces around it.
  const auto key = clean_text(config_.api_key);
  if (auto* failure = std::get_if<ErrorEvent>(&event)) {
    redact_error(failure->error, key);
  } else if (auto* completion = std::get_if<CompletionEvent>(&event);
             completion != nullptr &&
             contains_secret(completion->provider_request_id, key)) {
    completion->provider_request_id.clear();
  }
  event = bound_terminal_event(std::move(event));
  const auto pushed =
      events_->push(std::move(event), config_.limits.max_queued_event_bytes_per_turn);
  static_cast<void>(pushed);
  assert(pushed);
}

// Streamed payloads may not consume the per-turn reserve kept for the terminal
// event, so a turn's outcome always fits in the queue.
std::size_t WorkerActor::streamed_event_limit() const noexcept {
  return config_.limits.max_queued_event_bytes_per_turn - terminal_event_reserve;
}

void WorkerActor::publish_unhandled_failure(const TurnId turn_id) noexcept {
  try {
    publish_terminal_event(ErrorEvent{
        .turn_id = turn_id,
        .error = worker_error(ErrorCategory::invalid_state,
                              "worker could not process the accepted turn", turn_id),
    });
  } catch (...) {
    // Allocation failure is outside harness-cpp's semantic-failure contract. The
    // thread boundary still never permits an exception to escape.
    return;
  }
}

} // namespace harnesscpp::detail
