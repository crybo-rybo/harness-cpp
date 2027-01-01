#include "runtime/worker.hpp"

#include "kernel/error.hpp"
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
                         std::shared_ptr<CurlTransport> transport,
                         std::shared_ptr<CommandQueue> commands,
                         std::shared_ptr<EventQueue> events,
                         const std::uint64_t retry_jitter_seed)
    : config_(std::move(config)), provider_(std::move(provider)),
      transport_(std::move(transport)), commands_(std::move(commands)),
      events_(std::move(events)), retry_jitter_seed_(retry_jitter_seed) {}

void WorkerActor::run(const std::stop_token& stopped) noexcept {
  const std::stop_callback wake_transport{stopped, [this] { transport_->wake(); }};
  while (!stopped.stop_requested()) {
    while (auto command = commands_->try_pop()) {
      accept_command(std::move(*command));
    }
    wake_due_retries();
    start_waiting_requests();
    auto finished = transport_->poll(next_retry());
    if (stopped.stop_requested()) {
      break;
    }
    while (auto command = commands_->try_pop()) {
      accept_command(std::move(*command));
    }
    for (auto& [turn_id, result] : finished) {
      step(turn_id, [this, &result](ActiveTurn& turn) {
        return finish_attempt(turn, std::move(result));
      });
    }
  }
  // The transport outlives this actor, and its transfers write to these turns.
  for (const auto& [turn_id, turn] : turns_) {
    transport_->cancel(turn_id);
  }
}

void WorkerActor::accept_command(WorkerCommand command) {
  if (auto* send = std::get_if<SendTurnCommand>(&command)) {
    begin_turn(std::move(*send));
  } else if (const auto* cancel = std::get_if<CancelTurnCommand>(&command)) {
    step(cancel->turn_id, [](ActiveTurn& turn) { return turn.machine.cancel(); });
  } else if (auto* tool = std::get_if<ToolResultCommand>(&command)) {
    step(tool->turn_id, [tool](ActiveTurn& turn) {
      return tool->result
                 ? turn.machine.on_tool_result(std::move(*tool->result),
                                               std::chrono::steady_clock::now())
                 : turn.machine.on_host_failure(std::move(tool->result.error()));
    });
  } else if (auto* verdict = std::get_if<AnswerVerdictCommand>(&command)) {
    step(verdict->turn_id, [verdict](ActiveTurn& turn) {
      return turn.machine.on_answer_verdict(std::move(verdict->rejection),
                                            std::chrono::steady_clock::now());
    });
  }
}

void WorkerActor::begin_turn(SendTurnCommand command) {
  const auto turn_id = command.turn_id;
  TurnMachine machine{
      turn_id,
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
  turns_.emplace(turn_id, ActiveTurn{.id = turn_id, .machine = std::move(machine)});
  step(turn_id, [](ActiveTurn& turn) {
    return turn.machine.begin(std::chrono::steady_clock::now());
  });
}

void WorkerActor::wake_due_retries() {
  const auto now = std::chrono::steady_clock::now();
  for (auto next = turns_.begin(); next != turns_.end();) {
    // Moves on first, because a step can end its turn.
    const auto& [turn_id, turn] = *next++;
    if (now > turn.retry_window_end) {
      step(turn_id, [now](ActiveTurn& due) { return due.machine.on_retry_wake(now); });
    } else if (turn.retry_at && *turn.retry_at <= now) {
      // Leave the error in the machine until a slot opens. The window can
      // expire while this turn waits behind a slow request.
      step(turn_id, [this](ActiveTurn& due) -> std::optional<MachineAction> {
        due.retry_at.reset();
        waiting_.push_back(due.id);
        return std::nullopt;
      });
    }
  }
}

void WorkerActor::start_waiting_requests() {
  while (!waiting_.empty() &&
         transport_->in_flight() < config_.limits.max_concurrent_requests) {
    const auto turn_id = waiting_.front();
    waiting_.pop_front();
    step(turn_id, [this](ActiveTurn& turn) -> std::optional<MachineAction> {
      if (turn.pending) {
        auto issue = std::move(*turn.pending);
        turn.pending.reset();
        return start_attempt(turn, std::move(issue));
      }
      turn.retry_window_end = MachineTimePoint::max();
      auto action = turn.machine.on_retry_wake(std::chrono::steady_clock::now());
      if (action && std::holds_alternative<IssueModelRequest>(*action)) {
        return start_attempt(turn, std::get<IssueModelRequest>(std::move(*action)));
      }
      return action;
    });
  }
}

MachineTimePoint WorkerActor::next_retry() const noexcept {
  auto next = MachineTimePoint::max();
  for (const auto& [turn_id, turn] : turns_) {
    if (turn.retry_at) {
      next = std::min(next, *turn.retry_at);
    } else if (turn.retry_window_end < next) {
      // The last tick of the window is still eligible for dispatch.
      next = turn.retry_window_end + MachineTimePoint::duration{1};
    }
  }
  return next;
}

template <typename Input>
void WorkerActor::step(const TurnId turn_id, const Input& input) {
  const auto found = turns_.find(turn_id);
  if (found == turns_.end()) {
    return;
  }
  try {
    act(found->second, input(found->second));
  } catch (...) {
    // Reporting can throw again only when memory runs out, and then run() terminates.
    auto error = make_error(ErrorCategory::invalid_state,
                            "worker could not process the accepted turn");
    error.turn_id = turn_id;
    end_turn(turn_id, ErrorEvent{.turn_id = turn_id, .error = std::move(error)});
  }
}

// Without an action the turn waits for its transfer or for the host.
void WorkerActor::act(ActiveTurn& turn, std::optional<MachineAction> action) {
  while (action) {
    if (auto* issue = std::get_if<IssueModelRequest>(&*action)) {
      turn.pending = std::move(*issue);
      waiting_.push_back(turn.id);
      return;
    }
    if (const auto* wake = std::get_if<ScheduleRetryWake>(&*action)) {
      turn.retry_at = wake->deadline;
      turn.retry_window_end = wake->window_end;
      return;
    }
    if (auto* terminal = std::get_if<WorkerEvent>(&*action)) {
      end_turn(turn.id, std::move(*terminal));
      return;
    }
    if (auto* batch = std::get_if<PublishToolBatch>(&*action)) {
      if (events_->push_batch(std::move(batch->calls), streamed_event_limit())) {
        return;
      }
      action = turn.machine.on_host_failure(
          make_error(ErrorCategory::resource_limit,
                     "tool-call batch exceeds the configured queue limit"));
    } else {
      auto& answer = std::get<PublishAnswer>(*action);
      if (events_->push(std::move(answer.candidate), streamed_event_limit())) {
        return;
      }
      action = turn.machine.on_host_failure(
          make_error(ErrorCategory::resource_limit,
                     "the answer exceeds the configured queue limit"));
    }
  }
}

// Frees everything the turn holds before the host hears that it is over.
void WorkerActor::end_turn(const TurnId turn_id, WorkerEvent terminal) {
  transport_->cancel(turn_id);
  std::erase(waiting_, turn_id);
  turns_.erase(turn_id);
  publish_terminal_event(std::move(terminal));
}

// Takes the issued command by value because it holds the only request snapshot
// outside the machine. Everything after encoding reads the TransportRequest, so
// the snapshot is dropped at once: the machine is then its sole owner and a
// completion moves the transcript out instead of copying it.
std::optional<MachineAction> WorkerActor::start_attempt(ActiveTurn& turn,
                                                        IssueModelRequest issue) {
  turn.machine.on_attempt_started(std::chrono::steady_clock::now());
  auto request = provider_->make_request(config_, *issue.request);
  issue.request.reset();
  if (!request) {
    return fail_attempt(turn, std::move(request.error()));
  }
  turn.attempt.emplace(config_.limits);
  auto started = transport_->start(turn.id, std::move(*request),
                                   [this, &turn](const std::string_view chunk) {
                                     return consume_chunk(turn, chunk);
                                   });
  if (!started) {
    return fail_attempt(turn, std::move(started.error()));
  }
  return std::nullopt;
}

std::optional<MachineAction>
WorkerActor::finish_attempt(ActiveTurn& turn, Result<TransportResult> transfer) {
  auto response = read_response(turn, std::move(transfer));
  if (!response) {
    return fail_attempt(turn, std::move(response.error()));
  }
  turn.attempt.reset();
  return turn.machine.on_model_completed(std::move(*response),
                                         std::chrono::steady_clock::now());
}

std::optional<MachineAction> WorkerActor::fail_attempt(ActiveTurn& turn, Error error) {
  turn.attempt.reset();
  const auto retry_after = error.retry_after;
  const auto jitter =
      retry_jitter_sample(retry_jitter_seed_, turn.id, turn.machine.attempt_count());
  return turn.machine.on_attempt_failed(
      std::move(error), std::chrono::steady_clock::now(), retry_after, jitter);
}

Result<ModelResponse> WorkerActor::read_response(ActiveTurn& turn,
                                                 Result<TransportResult> transfer) {
  auto& attempt = *turn.attempt;
  auto refusal_or = [&](Error error, const std::string_view fallback_request_id = {}) {
    if (error.category != ErrorCategory::cancelled) {
      auto& partial = attempt.completed ? *attempt.completed : attempt.decode.response;
      const auto request_id = fallback_request_id.empty()
                                  ? std::string_view{error.provider_request_id}
                                  : fallback_request_id;
      if (auto refusal = observed_refusal(partial, request_id)) {
        return std::unexpected(std::move(*refusal));
      }
    }
    return std::unexpected(std::move(error));
  };
  if (!transfer) {
    return refusal_or(std::move(transfer.error()));
  }
  attempt.sse_events.clear();
  if (auto status = attempt.parser.finish(attempt.sse_events); !status) {
    return refusal_or(std::move(status.error()), transfer->provider_request_id);
  }
  if (auto status = consume_sse_events(turn); !status) {
    return refusal_or(std::move(status.error()), transfer->provider_request_id);
  }
  if (!attempt.completed) {
    return refusal_or(make_error(ErrorCategory::protocol,
                                 "provider stream ended without a completion event"),
                      transfer->provider_request_id);
  }
  auto response = std::move(*attempt.completed);
  if (response.provider_request_id.empty()) {
    response.provider_request_id = std::move(transfer->provider_request_id);
  }
  return response;
}

// The transport calls this for each piece of the response while the transfer runs.
Status WorkerActor::consume_chunk(ActiveTurn& turn, const std::string_view chunk) {
  auto& attempt = *turn.attempt;
  attempt.sse_events.clear();
  if (auto status = attempt.parser.push(chunk, attempt.sse_events); !status) {
    return status;
  }
  return consume_sse_events(turn);
}

Status WorkerActor::consume_sse_events(ActiveTurn& turn) {
  auto& attempt = *turn.attempt;
  for (const auto& event : attempt.sse_events) {
    attempt.provider_events.clear();
    if (auto status = provider_->parse_stream_event(
            event.name, event.data, attempt.decode, attempt.provider_events);
        !status) {
      return status;
    }
    if (auto status = consume_provider_events(turn); !status) {
      return status;
    }
  }
  return {};
}

// Provider events and machine transitions are consumed exactly once, so both
// take ownership of their payloads and streamed text moves through to the event
// queue. The event sink is the attempt's, so its elements are moved from and
// the vector is reused.
Status WorkerActor::consume_provider_events(ActiveTurn& turn) {
  auto& attempt = *turn.attempt;
  if (attempt.decode.semantic_output_consumed) {
    turn.machine.on_semantic_output();
  }
  for (auto& event : attempt.provider_events) {
    if (auto* text = std::get_if<ProviderTextDelta>(&event)) {
      auto delta = turn.machine.on_text_delta(std::move(text->text));
      if (delta && !events_->push(std::move(*delta), streamed_event_limit())) {
        return std::unexpected(
            make_error(ErrorCategory::resource_limit,
                       "turn events exceed the configured queue limit"));
      }
    } else if (auto* completed = std::get_if<ProviderCompleted>(&event)) {
      if (attempt.completed) {
        return std::unexpected(
            make_error(ErrorCategory::protocol,
                       "provider stream emitted more than one completion"));
      }
      attempt.completed = std::move(completed->response);
    }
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

} // namespace harnesscpp::detail
