#include "machine_test_support.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <vector>

using namespace std::chrono_literals;
using namespace harnesscpp::detail::machine_test;

static_assert(std::is_move_constructible_v<MachineAction>);
static_assert(std::is_move_constructible_v<WorkerEvent>);

namespace {

enum class TransitionOp : std::uint8_t {
  begin,
  text_delta,
  semantic_output,
  model_completed,
  attempt_failed,
  retry_wake,
  tool_result,
  host_failure,
  answer_verdict,
  cancel,
};

constexpr std::array all_ops{
    TransitionOp::begin,           TransitionOp::text_delta,
    TransitionOp::semantic_output, TransitionOp::model_completed,
    TransitionOp::attempt_failed,  TransitionOp::retry_wake,
    TransitionOp::tool_result,     TransitionOp::host_failure,
    TransitionOp::answer_verdict,  TransitionOp::cancel,
};

[[nodiscard]] bool invoke_op(TurnMachine& machine, const TransitionOp op) {
  switch (op) {
  case TransitionOp::begin:
    return machine.begin(at(0ms)).has_value();
  case TransitionOp::text_delta:
    return machine.on_text_delta("delta").has_value();
  case TransitionOp::semantic_output:
    machine.on_semantic_output();
    return false;
  case TransitionOp::model_completed:
    return machine.on_model_completed(text_response(), at(0ms)).has_value();
  case TransitionOp::attempt_failed:
    return machine
        .on_attempt_failed(error(harnesscpp::ErrorCategory::protocol), at(0ms))
        .has_value();
  case TransitionOp::retry_wake:
    return machine.on_retry_wake(at(100ms)).has_value();
  case TransitionOp::tool_result:
    return machine.on_tool_result(tool_result("call-1", "{}"), at(0ms)).has_value();
  case TransitionOp::host_failure:
    return machine.on_host_failure(error(harnesscpp::ErrorCategory::resource_limit))
        .has_value();
  case TransitionOp::answer_verdict:
    return machine.on_answer_verdict(std::nullopt, at(0ms)).has_value();
  case TransitionOp::cancel:
    return machine.cancel().has_value();
  }
  return false;
}

template <std::size_t N>
[[nodiscard]] std::vector<TransitionOp>
ops_except(const std::array<TransitionOp, N>& allowed) {
  std::vector<TransitionOp> disallowed;
  for (const auto op : all_ops) {
    bool is_allowed = false;
    for (const auto candidate : allowed) {
      if (op == candidate) {
        is_allowed = true;
        break;
      }
    }
    if (!is_allowed) {
      disallowed.push_back(op);
    }
  }
  return disallowed;
}

// Applies each disallowed operation to a fresh machine that setup puts in the
// phase under test.
template <typename Setup>
void check_illegal_transitions(const std::vector<TransitionOp>& ops,
                               const Setup setup) {
  for (const auto op : ops) {
    INFO("operation " << static_cast<int>(op));
    auto machine = make_machine();
    setup(machine);
    const auto original_phase = machine.phase();
    const auto original_attempts = machine.attempt_count();
    CHECK_FALSE(invoke_op(machine, op));
    CHECK(machine.phase() == original_phase);
    CHECK(machine.attempt_count() == original_attempts);
  }
}

} // namespace

TEST_CASE("queued turn issues its first model attempt") {
  auto machine = make_machine();

  CHECK(machine.phase() == MachinePhase::queued);
  CHECK(machine.attempt_count() == 0);

  const auto action = machine.begin(at(250ms));
  const auto& command = expect_action<IssueModelRequest>(action);

  CHECK(command.turn_id == turn_id);
  CHECK(command.request->system_prompt == "Be concise.");
  CHECK(machine.phase() == MachinePhase::awaiting_model);
  CHECK(machine.attempt_count() == 1);
}

TEST_CASE("non-streaming completion emits one transactional commit intent") {
  auto machine = make_machine();
  begin(machine);

  ModelResponse response{
      .content = {TextBlock{.text = "answer"}},
      .finish_reason = FinishReason::completed,
      .usage = {.input_tokens = 4, .output_tokens = 2},
      .provider_request_id = "provider-id",
  };
  const auto action = machine.on_model_completed(std::move(response), at(0ms));
  const auto& command = expect_action<CompletionEvent>(action);

  CHECK(command.turn_id == turn_id);
  CHECK(command.attempt_count == 1);
  CHECK(command.finish_reason == FinishReason::completed);
  CHECK(command.tool_round_count == 0);
  CHECK(command.tool_call_count == 0);
  CHECK(command.provider_request_id == "provider-id");
  CHECK(command.usage.input_tokens == 4);
  // The transcript is the request's own message list, so it opens with the user
  // message the turn was built from and ends with the assistant reply.
  REQUIRE(command.transcript.size() == 2);
  CHECK(command.transcript.front().role == Role::user);
  CHECK(command.transcript.back().role == Role::assistant);
  REQUIRE(command.transcript.back().content.size() == 1);
  CHECK(std::get<TextBlock>(command.transcript.back().content.front()).text ==
        "answer");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("empty text blocks are dropped before the exchange is committed") {
  auto machine = make_machine();
  begin(machine);

  ModelResponse response{
      .content = {TextBlock{.text = ""}, TextBlock{.text = "hi"}},
      .finish_reason = FinishReason::completed,
  };
  const auto action = machine.on_model_completed(std::move(response), at(0ms));
  const auto& command = expect_action<CompletionEvent>(action);

  // The transcript opens with the turn's user message.
  REQUIRE(command.transcript.size() == 2);
  const auto& assistant = command.transcript.back();
  CHECK(assistant.role == Role::assistant);
  REQUIRE(assistant.content.size() == 1);
  CHECK(std::get<TextBlock>(assistant.content.front()).text == "hi");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("a response carrying no content fails the turn instead of committing") {
  auto machine = make_machine();
  begin(machine);

  std::vector<ContentBlock> content;
  SECTION("one empty text block") { content.push_back(TextBlock{.text = ""}); }
  SECTION("no blocks at all") {}

  ModelResponse response{
      .content = std::move(content),
      .finish_reason = FinishReason::completed,
  };
  const auto action = machine.on_model_completed(std::move(response), at(0ms));
  const auto& error = expect_action<ErrorEvent>(action).error;

  CHECK(error.category == harnesscpp::ErrorCategory::protocol);
  CHECK(error.message == "model response contained no content");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("a tool round starts without the response's empty text block") {
  auto machine = make_machine();
  begin(machine);

  const auto published = machine.on_model_completed(
      tool_response({TextBlock{.text = ""}, tool_call("call-1", "lookup")}), at(0ms));
  CHECK(only_tool_call(published).call.id == "call-1");

  const auto issued = machine.on_tool_result(
      {
          .tool_call_id = "call-1",
          .result = schemacpp::Json{.text = R"({"ok":true})"},
      },
      at(1ms));
  static_cast<void>(expect_action<IssueModelRequest>(issued));

  const auto completed = machine.on_model_completed(
      {
          .content = {TextBlock{.text = "done"}},
          .finish_reason = FinishReason::completed,
      },
      at(0ms));
  const auto& commit = expect_action<CompletionEvent>(completed);

  // user, assistant tool round, tool results, final assistant.
  REQUIRE(commit.transcript.size() == 4);
  const auto& assistant = commit.transcript[1];
  CHECK(assistant.role == Role::assistant);
  REQUIRE(assistant.content.size() == 1);
  CHECK(std::get<ToolCallBlock>(assistant.content.front()).id == "call-1");
}

TEST_CASE("terminal transitions release the model request snapshot") {
  const auto history = std::make_shared<std::vector<Message>>();
  auto model_request = request();
  model_request.history = history;
  TurnMachine machine{turn_id, std::move(model_request), retry_policy(), tool_policy()};
  auto issued = machine.begin(at(0ms));
  issued.reset();
  REQUIRE(history.use_count() == 2);

  SECTION("completion") {
    const auto completed = machine.on_model_completed(text_response(), at(0ms));
    static_cast<void>(expect_action<CompletionEvent>(completed));
    CHECK(history.use_count() == 1);
  }

  SECTION("failure") {
    const auto failed =
        machine.on_attempt_failed(error(harnesscpp::ErrorCategory::protocol), at(0ms));
    static_cast<void>(expect_action<ErrorEvent>(failed));
    CHECK(history.use_count() == 1);
  }

  SECTION("cancellation") {
    const auto cancelled = machine.cancel();
    static_cast<void>(expect_action<CancelledEvent>(cancelled));
    CHECK(history.use_count() == 1);
  }
}

TEST_CASE("text deltas enter streaming and preserve attempt correlation") {
  auto machine = make_machine();
  begin(machine);

  const auto first = machine.on_text_delta("hel");
  REQUIRE(first);
  CHECK(first->turn_id == turn_id);
  CHECK(first->text == "hel");
  CHECK(machine.attempt_count() == 1);
  CHECK(machine.phase() == MachinePhase::streaming);

  const auto second = machine.on_text_delta("lo");
  REQUIRE(second);
  CHECK(second->turn_id == turn_id);
  CHECK(second->text == "lo");
  CHECK(machine.attempt_count() == 1);

  const auto completed = machine.on_model_completed(text_response(), at(0ms));
  static_cast<void>(expect_action<CompletionEvent>(completed));
}

TEST_CASE("transient pre-output failure schedules a deterministic retry") {
  auto machine = make_machine();
  begin(machine, 1s);

  const auto failed = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::rate_limit), at(1100ms), 400ms, 1.0);
  const auto& schedule = expect_action<ScheduleRetryWake>(failed);

  CHECK(schedule.deadline == at(1500ms));
  CHECK(machine.phase() == MachinePhase::retry_wait);
  CHECK(machine.attempt_count() == 1);

  const auto wake = machine.on_retry_wake(at(1500ms));
  static_cast<void>(expect_action<IssueModelRequest>(wake));
  CHECK(machine.attempt_count() == 2);
  CHECK(machine.phase() == MachinePhase::awaiting_model);
}

TEST_CASE("retry deadlines saturate at the steady clock maximum") {
  auto policy = retry_policy();
  policy.initial_backoff = 10ms;
  policy.max_backoff = 10ms;
  policy.max_elapsed = 100ms;
  auto machine = make_machine(policy);
  const auto started = MachineTimePoint::max() - 5ms;
  const auto begun = machine.begin(started);
  static_cast<void>(expect_action<IssueModelRequest>(begun));

  const auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), started);
  const auto& schedule = expect_action<ScheduleRetryWake>(failed);
  CHECK(schedule.deadline == MachineTimePoint::max());

  const auto wake = machine.on_retry_wake(schedule.deadline);
  static_cast<void>(expect_action<IssueModelRequest>(wake));
  CHECK(machine.attempt_count() == 2);
}

TEST_CASE("retry durations larger than the steady clock range saturate") {
  using Milliseconds = std::chrono::milliseconds;
  constexpr auto maximum = Milliseconds{std::numeric_limits<Milliseconds::rep>::max()};
  auto policy = retry_policy();
  policy.initial_backoff = maximum;
  policy.max_backoff = maximum;
  policy.max_elapsed = maximum;
  auto machine = make_machine(policy);
  begin(machine);

  const auto failed = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::network), MachineTimePoint{});
  const auto& schedule = expect_action<ScheduleRetryWake>(failed);
  CHECK(schedule.deadline == MachineTimePoint::max());

  const auto wake = machine.on_retry_wake(schedule.deadline);
  static_cast<void>(expect_action<IssueModelRequest>(wake));
  CHECK(machine.attempt_count() == 2);
}

TEST_CASE("machine integrates exponential backoff and injected jitter") {
  auto policy = retry_policy();
  policy.jitter_ratio = 0.5;
  auto machine = make_machine(policy);
  begin(machine);

  const auto first_failure = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::network), at(0ms), std::nullopt, 1.0);
  const auto& first_schedule = expect_action<ScheduleRetryWake>(first_failure);
  CHECK(first_schedule.deadline == at(150ms));

  const auto first_wake = machine.on_retry_wake(at(150ms));
  static_cast<void>(expect_action<IssueModelRequest>(first_wake));
  const auto second_failure = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::network), at(200ms), std::nullopt, -1.0);
  const auto& second_schedule = expect_action<ScheduleRetryWake>(second_failure);
  CHECK(second_schedule.deadline == at(300ms));
}

TEST_CASE("attempt cap publishes the last retryable error") {
  auto policy = retry_policy();
  policy.max_attempts = 2;
  auto machine = make_machine(policy);
  begin(machine);

  auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(0ms));
  const auto deadline = expect_action<ScheduleRetryWake>(failed).deadline;
  auto wake = machine.on_retry_wake(deadline);
  static_cast<void>(expect_action<IssueModelRequest>(wake));

  failed = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::network, "second failure"), at(200ms));
  const auto& terminal = expect_action<ErrorEvent>(failed);
  CHECK(terminal.error.message == "second failure");
  CHECK(terminal.error.retryable);
  CHECK(terminal.error.attempt == 2);
  CHECK(terminal.error.turn_id == turn_id);
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("elapsed retry cap rejects waits beyond the deadline") {
  auto policy = retry_policy();
  policy.initial_backoff = 200ms;
  policy.max_elapsed = 1s;

  SECTION("failure arrives after the elapsed deadline") {
    auto machine = make_machine(policy);
    begin(machine);
    const auto failed = machine.on_attempt_failed(
        error(harnesscpp::ErrorCategory::network), at(1001ms));
    static_cast<void>(expect_action<ErrorEvent>(failed));
  }

  SECTION("computed wake would cross the elapsed deadline") {
    auto machine = make_machine(policy);
    begin(machine);
    const auto failed =
        machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(900ms));
    static_cast<void>(expect_action<ErrorEvent>(failed));
  }

  SECTION("the last tick of the retry window is eligible") {
    auto machine = make_machine(policy);
    begin(machine);
    const auto failed =
        machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(0ms));
    const auto& schedule = expect_action<ScheduleRetryWake>(failed);
    CHECK(schedule.window_end == at(1s));
    static_cast<void>(
        expect_action<IssueModelRequest>(machine.on_retry_wake(schedule.window_end)));
  }

  SECTION("delayed wake does not start an attempt after the deadline") {
    auto machine = make_machine(policy);
    begin(machine);
    const auto failed =
        machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(0ms));
    static_cast<void>(expect_action<ScheduleRetryWake>(failed));
    const auto wake = machine.on_retry_wake(at(1001ms));
    static_cast<void>(expect_action<ErrorEvent>(wake));
  }
}

TEST_CASE("the retry window opens when the first attempt goes out") {
  auto policy = retry_policy();
  policy.initial_backoff = 200ms;
  policy.max_elapsed = 1s;
  auto machine = make_machine(policy);
  begin(machine);
  // The request waited five seconds for a free slot, which costs it no retry.
  machine.on_attempt_started(at(5s));
  const auto first =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(5100ms));
  CHECK(expect_action<ScheduleRetryWake>(first).window_end == at(6s));
  static_cast<void>(
      expect_action<IssueModelRequest>(machine.on_retry_wake(at(5300ms))));

  // A later attempt does not open the window again.
  machine.on_attempt_started(at(5900ms));
  const auto second =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(5900ms));
  static_cast<void>(expect_action<ErrorEvent>(second));
}

TEST_CASE("semantic output prevents automatic retry") {
  auto machine = make_machine();
  begin(machine);
  machine.on_semantic_output();
  CHECK(machine.phase() == MachinePhase::streaming);

  const auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(1ms));
  const auto& command = expect_action<ErrorEvent>(failed);

  CHECK(command.error.retryable);
  CHECK(command.error.attempt == 1);
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("repeated semantic output remains in streaming") {
  auto machine = make_machine();
  enter_streaming(machine);

  machine.on_semantic_output();
  CHECK(machine.phase() == MachinePhase::streaming);
}

TEST_CASE("non-retryable categories terminate without a wake") {
  using harnesscpp::ErrorCategory;
  const std::array categories{
      ErrorCategory::invalid_config,   ErrorCategory::invalid_state,
      ErrorCategory::invalid_argument, ErrorCategory::busy,
      ErrorCategory::authentication,   ErrorCategory::protocol,
      ErrorCategory::resource_limit,   ErrorCategory::tool,
      ErrorCategory::max_tool_rounds,  ErrorCategory::refused,
  };

  for (const auto category : categories) {
    auto machine = make_machine();
    begin(machine);
    const auto failed = machine.on_attempt_failed(error(category), at(1ms));
    const auto& command = expect_action<ErrorEvent>(failed);
    CHECK(command.error.category == category);
    CHECK_FALSE(command.error.retryable);
    CHECK(machine.phase() == MachinePhase::terminal);
  }
}

TEST_CASE("transport cancellation maps to the cancelled terminal channel") {
  auto machine = make_machine();
  begin(machine);

  const auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::cancelled), at(1ms));

  CHECK(expect_action<CancelledEvent>(failed).turn_id == turn_id);
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("error commands carry stable turn and attempt correlation") {
  auto machine = make_machine();
  begin(machine);

  const auto failed = machine.on_attempt_failed(
      error(harnesscpp::ErrorCategory::authentication, "denied"), at(25ms));
  const auto& output = expect_action<ErrorEvent>(failed).error;

  CHECK(output.category == harnesscpp::ErrorCategory::authentication);
  CHECK(output.message == "denied");
  CHECK(output.provider_detail == "sanitized detail");
  CHECK(output.provider_request_id == "request-123");
  CHECK(output.turn_id == turn_id);
  CHECK(output.attempt == 1);
}

TEST_CASE("cancellation terminates every live phase without I/O") {
  SECTION("queued") {
    auto machine = make_machine();
    const auto action = machine.cancel();
    CHECK(expect_action<CancelledEvent>(action).turn_id == turn_id);
    CHECK(machine.attempt_count() == 0);
  }

  SECTION("awaiting model") {
    auto machine = make_machine();
    begin(machine);
    static_cast<void>(expect_action<CancelledEvent>(machine.cancel()));
  }

  SECTION("streaming") {
    auto machine = make_machine();
    enter_streaming(machine);
    static_cast<void>(expect_action<CancelledEvent>(machine.cancel()));
  }

  SECTION("retry wait") {
    auto machine = make_machine();
    enter_retry_wait(machine);
    static_cast<void>(expect_action<CancelledEvent>(machine.cancel()));
  }

  SECTION("awaiting tool") {
    auto machine = make_machine();
    enter_awaiting_tool(machine);
    static_cast<void>(expect_action<CancelledEvent>(machine.cancel()));
  }

  SECTION("awaiting answer") {
    auto machine = make_machine();
    enter_awaiting_answer(machine);
    static_cast<void>(expect_action<CancelledEvent>(machine.cancel()));
  }
}

TEST_CASE("request phases reject illegal transitions without mutation") {
  SECTION("queued accepts only begin or cancel") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::begin, TransitionOp::cancel}),
        [](TurnMachine&) {});
  }

  SECTION("awaiting model rejects begin, wake, and tool result") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::text_delta, TransitionOp::semantic_output,
                              TransitionOp::model_completed,
                              TransitionOp::attempt_failed, TransitionOp::cancel}),
        [](TurnMachine& machine) { begin(machine); });
  }

  SECTION("streaming rejects begin, wake, and tool result") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::text_delta, TransitionOp::semantic_output,
                              TransitionOp::model_completed,
                              TransitionOp::attempt_failed, TransitionOp::cancel}),
        enter_streaming);
  }
}

TEST_CASE("waiting phases reject illegal transitions without mutation") {
  SECTION("retry wait accepts only wake or cancel") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::retry_wake, TransitionOp::cancel}),
        enter_retry_wait);
  }

  SECTION("awaiting tool accepts only a tool result or cancel") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::tool_result, TransitionOp::host_failure,
                              TransitionOp::cancel}),
        enter_awaiting_tool);
  }

  SECTION("awaiting answer accepts only a verdict, a host failure or cancel") {
    check_illegal_transitions(
        ops_except(std::array{TransitionOp::answer_verdict, TransitionOp::host_failure,
                              TransitionOp::cancel}),
        enter_awaiting_answer);
  }
}

TEST_CASE("retry wakes cannot arrive early") {
  auto machine = make_machine();
  enter_retry_wait(machine);
  const auto early = machine.on_retry_wake(at(99ms));
  CHECK_FALSE(early);
  CHECK(machine.phase() == MachinePhase::retry_wait);

  const auto due = machine.on_retry_wake(at(100ms));
  static_cast<void>(expect_action<IssueModelRequest>(due));
  CHECK(machine.attempt_count() == 2);
}

// Only the first terminal event counts; every later event, terminal or not, is
// ignored.
TEST_CASE("terminal state ignores every later event") {
  const std::array terminal_ops{
      TransitionOp::model_completed,
      TransitionOp::attempt_failed,
      TransitionOp::cancel,
  };
  for (const auto terminal_op : terminal_ops) {
    INFO("terminal op " << static_cast<int>(terminal_op));
    auto machine = make_machine();
    begin(machine);
    std::optional<MachineAction> ended;
    switch (terminal_op) {
    case TransitionOp::model_completed:
      ended = machine.on_model_completed(text_response(), at(0ms));
      break;
    case TransitionOp::attempt_failed:
      ended = machine.on_attempt_failed(error(harnesscpp::ErrorCategory::protocol),
                                        at(1ms));
      break;
    case TransitionOp::cancel:
      ended = machine.cancel();
      break;
    default:
      break;
    }
    CHECK(is_terminal_action(ended));
    CHECK(machine.phase() == MachinePhase::terminal);

    for (const auto op : all_ops) {
      CHECK_FALSE(invoke_op(machine, op));
      CHECK(machine.phase() == MachinePhase::terminal);
    }
  }
}
