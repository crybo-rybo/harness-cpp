#include "machine_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <string>
#include <utility>
#include <variant>

using namespace std::chrono_literals;
using namespace harnesscpp::detail::machine_test;

TEST_CASE("usage overflow is rejected instead of wrapping") {
  const auto overflow_after = [](harnesscpp::Usage first_usage,
                                 harnesscpp::Usage final_usage) {
    auto machine = make_machine();
    begin(machine);
    auto response = tool_response();
    response.usage = first_usage;
    auto published = machine.on_model_completed(std::move(response), at(0ms));
    static_cast<void>(only_tool_call(published));
    auto issue = machine.on_tool_result(tool_result("call-1", "{}"), at(1ms));
    static_cast<void>(expect_action<IssueModelRequest>(issue));

    auto final = final_response();
    final.usage = final_usage;
    const auto overflow = machine.on_model_completed(std::move(final), at(0ms));
    CHECK(expect_action<ErrorEvent>(overflow).error.category ==
          harnesscpp::ErrorCategory::protocol);
  };

  SECTION("input usage") {
    overflow_after({.input_tokens = std::numeric_limits<std::uint64_t>::max()},
                   {.input_tokens = 1});
  }

  SECTION("output usage") {
    overflow_after({.output_tokens = std::numeric_limits<std::uint64_t>::max()},
                   {.output_tokens = 1});
  }

  SECTION("cached input") {
    overflow_after({.cached_input_tokens = std::numeric_limits<std::uint64_t>::max()},
                   {.cached_input_tokens = 1});
  }

  SECTION("input written to the cache") {
    overflow_after(
        {.cache_write_input_tokens = std::numeric_limits<std::uint64_t>::max()},
        {.cache_write_input_tokens = 1});
  }
}

TEST_CASE("tool exchange budget rejects an assistant round before dispatch") {
  auto response = tool_response();
  const Message assistant{
      .role = Role::assistant,
      .content = response.content,
  };
  auto tools = tool_policy();
  tools.max_exchange_bytes = message_payload_bytes(assistant) - 1;
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);

  const auto rejected = machine.on_model_completed(std::move(response), at(0ms));

  const auto& error = expect_action<ErrorEvent>(rejected).error;
  CHECK(error.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(error.provider_request_id == "tool-request");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("tool exchange budget is exact across every ordered result") {
  auto response = tool_response({
      tool_call("call-a", "first"),
      tool_call("call-b", "second"),
  });
  const Message assistant{
      .role = Role::assistant,
      .content = response.content,
  };
  const ToolResultBlock first_result{
      .tool_call_id = "call-a",
      .result = schemacpp::Json{.text = "{}"},
  };
  const ToolResultBlock second_result{
      .tool_call_id = "call-b",
      .result = schemacpp::Json{.text = "{}"},
  };
  auto tools = tool_policy();
  tools.max_exchange_bytes = message_payload_bytes(assistant) +
                             content_payload_bytes(first_result) +
                             content_payload_bytes(second_result);
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);

  const auto calls = machine.on_model_completed(std::move(response), at(0ms));
  REQUIRE(expect_action<PublishToolBatch>(calls).calls.size() == 2);
  CHECK_FALSE(machine.on_tool_result(tool_result("call-a", "{}"), at(1ms)));
  const auto next = machine.on_tool_result(tool_result("call-b", "{}"), at(2ms));
  static_cast<void>(expect_action<IssueModelRequest>(next));
}

TEST_CASE("cumulative tool results cannot cross the exchange budget") {
  auto response = tool_response({
      tool_call("call-a", "first"),
      tool_call("call-b", "second"),
  });
  const Message assistant{
      .role = Role::assistant,
      .content = response.content,
  };
  const ToolResultBlock result_block{
      .tool_call_id = "call-a",
      .result = schemacpp::Json{.text = "{}"},
  };
  auto tools = tool_policy();
  tools.max_exchange_bytes =
      message_payload_bytes(assistant) + (2 * content_payload_bytes(result_block)) - 1;
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);
  static_cast<void>(machine.on_model_completed(std::move(response), at(0ms)));
  CHECK_FALSE(machine.on_tool_result(tool_result("call-a", "{}"), at(1ms)));

  const auto rejected = machine.on_tool_result(tool_result("call-b", "{}"), at(2ms));

  const auto& error = expect_action<ErrorEvent>(rejected).error;
  CHECK(error.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(error.provider_request_id == "tool-request");
}

TEST_CASE("final completion must fit the remaining exchange budget") {
  auto tools = tool_policy();
  tools.max_exchange_bytes = 3;
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);

  const auto rejected = machine.on_model_completed(final_response("done"), at(0ms));

  const auto& error = expect_action<ErrorEvent>(rejected).error;
  CHECK(error.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(error.provider_request_id == "final-request");
}

TEST_CASE("thinking is bounded separately without taking committed exchange bytes") {
  auto response = tool_response();
  response.thinking = {
      {.value = ThinkingText{.thinking = std::string(30, 't'),
                             .signature = std::string(20, 's')}},
      {.value = RedactedThinking{.data = std::string(14, 'r')}},
  };
  constexpr std::size_t thinking_bytes = 64;
  const auto call_bytes = content_payload_bytes(response.content.front());
  const auto result = tool_result("call-1", R"({"ok":true})");
  const auto result_bytes = content_payload_bytes(result);
  auto tools = tool_policy();

  SECTION("thinking exceeding the turn budget is rejected before dispatch") {
    tools.max_exchange_bytes = thinking_bytes - 1;
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto rejected = machine.on_model_completed(response, at(0ms));
    CHECK(expect_action<ErrorEvent>(rejected).error.category ==
          harnesscpp::ErrorCategory::resource_limit);
  }

  SECTION(
      "large thinking near the limit leaves committed budget for results and reply") {
    constexpr std::size_t reply_bytes = 32;
    tools.max_exchange_bytes = call_bytes + result_bytes + reply_bytes;
    REQUIRE(thinking_bytes <= tools.max_exchange_bytes);
    REQUIRE(call_bytes + thinking_bytes + result_bytes > tools.max_exchange_bytes);

    for (const std::size_t excess : {0, 1}) {
      CAPTURE(excess);
      auto machine = make_machine(retry_policy(), tools);
      begin(machine);
      const auto published = machine.on_model_completed(response, at(0ms));
      CHECK(only_tool_call(published).remaining_exchange_bytes ==
            result_bytes + reply_bytes);
      static_cast<void>(
          expect_action<IssueModelRequest>(machine.on_tool_result(result, at(1ms))));
      const auto finished = machine.on_model_completed(
          final_response(std::string(reply_bytes + excess, 'a')), at(2ms));
      if (excess == 0) {
        CHECK(expect_action<CompletionEvent>(finished).transcript.size() == 4);
      } else {
        CHECK(expect_action<ErrorEvent>(finished).error.category ==
              harnesscpp::ErrorCategory::resource_limit);
      }
    }
  }

  SECTION("large thinking does not block soft-stop completion at the round limit") {
    const auto dropped = tool_call("call-2", "again");
    tools.max_rounds = 1;
    tools.limit_policy = harnesscpp::ToolRoundLimitPolicy::complete;
    tools.max_exchange_bytes =
        call_bytes + result_bytes + content_payload_bytes(dropped) + 11;
    REQUIRE(thinking_bytes <= tools.max_exchange_bytes);
    REQUIRE(call_bytes + thinking_bytes + result_bytes > tools.max_exchange_bytes);

    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    static_cast<void>(only_tool_call(machine.on_model_completed(response, at(0ms))));
    static_cast<void>(
        expect_action<IssueModelRequest>(machine.on_tool_result(result, at(1ms))));
    const auto stopped = machine.on_model_completed(
        tool_response({TextBlock{.text = "wrapping up"}, dropped}), at(2ms));
    const auto& commit = expect_action<CompletionEvent>(stopped);
    CHECK(commit.finish_reason == harnesscpp::FinishReason::tool_round_limit);
    CHECK(commit.unexecuted_tool_calls.size() == 1);
    CHECK(commit.transcript.size() == 4);
  }
}

TEST_CASE("framework failures preserve their own provider correlation") {
  auto machine = make_machine();
  enter_awaiting_tool(machine);
  auto dispatch_error =
      error(harnesscpp::ErrorCategory::resource_limit, "dispatch failed");
  dispatch_error.provider_request_id = "dispatch-request";

  const auto failed = machine.on_host_failure(std::move(dispatch_error));

  CHECK(expect_action<ErrorEvent>(failed).error.provider_request_id ==
        "dispatch-request");
}

namespace {

// Runs exactly one tool round on a machine whose cap is one, leaving it awaiting
// the response that will ask for a second round it cannot have.
void run_one_round(TurnMachine& machine) {
  begin(machine);
  const auto first = machine.on_model_completed(tool_response(), at(0ms));
  static_cast<void>(only_tool_call(first));
  const auto issue =
      machine.on_tool_result(tool_result("call-1", R"({"ok":true})"), at(1ms));
  static_cast<void>(expect_action<IssueModelRequest>(issue));
}

[[nodiscard]] ToolLoopPolicy soft_stop_policy() {
  auto tools = tool_policy();
  tools.max_rounds = 1;
  tools.limit_policy = harnesscpp::ToolRoundLimitPolicy::complete;
  return tools;
}

} // namespace

TEST_CASE(
    "soft-stop round limit commits the final text and reports its dropped calls") {
  auto machine = make_machine(retry_policy(), soft_stop_policy());
  run_one_round(machine);

  const auto stopped = machine.on_model_completed(tool_response({
                                                      TextBlock{.text = "wrapping up"},
                                                      tool_call("call-2", "again"),
                                                  }),
                                                  at(0ms));

  const auto& commit = expect_action<CompletionEvent>(stopped);
  CHECK(commit.finish_reason == harnesscpp::FinishReason::tool_round_limit);
  CHECK(commit.tool_round_count == 1);
  CHECK(commit.tool_call_count == 1);
  CHECK(commit.provider_request_id == "tool-request");
  // Two responses of the same shape, both counted, the stopping one included.
  CHECK(commit.usage.input_tokens == 4);
  CHECK(commit.usage.output_tokens == 6);
  REQUIRE(commit.unexecuted_tool_calls.size() == 1);
  CHECK(commit.unexecuted_tool_calls.front().id == "call-2");
  CHECK(commit.unexecuted_tool_calls.front().name == "again");
  CHECK(commit.unexecuted_tool_calls.front().arguments.text == R"({"x":1})");
  // The committed assistant message keeps the text and none of the calls.
  REQUIRE(commit.transcript.size() == 4);
  const auto& last = commit.transcript.back();
  CHECK(last.role == Role::assistant);
  REQUIRE(last.content.size() == 1);
  CHECK(std::get<TextBlock>(last.content.front()).text == "wrapping up");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("a calls-only response at the soft-stop limit commits no empty message") {
  auto machine = make_machine(retry_policy(), soft_stop_policy());
  run_one_round(machine);

  const auto stopped = machine.on_model_completed(
      tool_response({tool_call("call-2", "again")}), at(0ms));

  const auto& commit = expect_action<CompletionEvent>(stopped);
  CHECK(commit.finish_reason == harnesscpp::FinishReason::tool_round_limit);
  REQUIRE(commit.unexecuted_tool_calls.size() == 1);
  // Every committed message holds at least one block, so the transcript stops at
  // the previous round's results rather than gaining an empty assistant message.
  REQUIRE(commit.transcript.size() == 3);
  const auto& last = commit.transcript.back();
  CHECK(last.role == Role::user);
  REQUIRE(last.content.size() == 1);
  CHECK(std::get<ToolResultBlock>(last.content.front()).tool_call_id == "call-1");
}

TEST_CASE("dropped calls must fit the remaining exchange budget") {
  const Message round_assistant{
      .role = Role::assistant,
      .content = tool_response().content,
  };
  const ToolResultBlock round_result{
      .tool_call_id = "call-1",
      .result = schemacpp::Json{.text = R"({"ok":true})"},
  };
  const auto dropped = tool_call("call-2", "again");
  // Room for the round that runs, one byte short of the calls it may not run.
  auto tools = soft_stop_policy();
  tools.max_exchange_bytes = message_payload_bytes(round_assistant) +
                             content_payload_bytes(round_result) +
                             content_payload_bytes(dropped) - 1;
  auto machine = make_machine(retry_policy(), tools);
  run_one_round(machine);

  const auto rejected = machine.on_model_completed(tool_response({
                                                       TextBlock{.text = "wrapping up"},
                                                       dropped,
                                                   }),
                                                   at(0ms));

  const auto& error = expect_action<ErrorEvent>(rejected).error;
  CHECK(error.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(error.provider_request_id == "tool-request");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("untyped turns disable tools on follow-up requests once max_tool_calls is "
          "reached") {
  auto tools = tool_policy();
  tools.max_tool_calls = 2;
  auto machine = make_machine(retry_policy(), tools);

  const auto initial = machine.begin(at(0ms));
  const auto initial_snapshot = expect_action<IssueModelRequest>(initial).request;
  CHECK_FALSE(initial_snapshot->disable_tools);

  // Round 1: one tool call (under budget of 2) keeps tools enabled.
  static_cast<void>(only_tool_call(machine.on_model_completed(
      tool_response({tool_call("call-1", "lookup")}), at(0ms))));
  const auto after_first = machine.on_tool_result(tool_result("call-1", "{}"), at(1ms));
  const auto first_followup = expect_action<IssueModelRequest>(after_first).request;
  CHECK_FALSE(first_followup->disable_tools);

  // Round 2: second tool call reaches the budget, so the next request disables tools.
  static_cast<void>(only_tool_call(machine.on_model_completed(
      tool_response({tool_call("call-2", "lookup")}), at(0ms))));
  const auto after_second =
      machine.on_tool_result(tool_result("call-2", "{}"), at(2ms));
  const auto second_followup = expect_action<IssueModelRequest>(after_second).request;
  CHECK(second_followup->disable_tools);
  // Prior snapshots are never mutated in place.
  CHECK_FALSE(initial_snapshot->disable_tools);
  CHECK_FALSE(first_followup->disable_tools);
}

TEST_CASE("untyped turns disable tools after a single round overshoots "
          "max_tool_calls") {
  auto tools = tool_policy();
  tools.max_tool_calls = 2;
  auto machine = make_machine(retry_policy(), tools);

  const auto initial = machine.begin(at(0ms));
  const auto initial_snapshot = expect_action<IssueModelRequest>(initial).request;
  CHECK_FALSE(initial_snapshot->disable_tools);

  const auto dispatched = machine.on_model_completed(tool_response({
                                                         tool_call("call-1", "lookup"),
                                                         tool_call("call-2", "lookup"),
                                                         tool_call("call-3", "lookup"),
                                                     }),
                                                     at(0ms));
  REQUIRE(expect_action<PublishToolBatch>(dispatched).calls.size() == 3);
  CHECK_FALSE(machine.on_tool_result(tool_result("call-1", "{}"), at(1ms)));
  CHECK_FALSE(machine.on_tool_result(tool_result("call-2", "{}"), at(2ms)));
  const auto followup =
      machine.on_tool_result(tool_result("call-3", R"({"error":"limit"})"), at(3ms));
  CHECK(expect_action<IssueModelRequest>(followup).request->disable_tools);
  CHECK_FALSE(initial_snapshot->disable_tools);
}

TEST_CASE("untyped turns without max_tool_calls keep tools enabled across rounds") {
  auto machine = make_machine(retry_policy(), tool_policy());
  begin(machine);

  static_cast<void>(
      only_tool_call(machine.on_model_completed(tool_response(), at(0ms))));
  const auto next = machine.on_tool_result(tool_result("call-1", "{}"), at(1ms));
  CHECK_FALSE(expect_action<IssueModelRequest>(next).request->disable_tools);
}
