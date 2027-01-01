#include "machine_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
using namespace harnesscpp::detail::machine_test;

namespace {

const Message& message_at(const std::vector<Message>& messages, const std::size_t index,
                          const Role role) {
  REQUIRE(index < messages.size());
  CHECK(messages[index].role == role);
  return messages[index];
}

[[nodiscard]] const ToolCallBlock* find_call(const std::vector<ContentBlock>& content,
                                             const std::string_view id) {
  for (const auto& block : content) {
    const auto* call = std::get_if<ToolCallBlock>(&block);
    if (call != nullptr && call->id == id) {
      return call;
    }
  }
  return nullptr;
}

void check_rejected_response(ModelResponse response,
                             const harnesscpp::ErrorCategory category) {
  const auto provider_request_id = response.provider_request_id;
  auto machine = make_machine();
  begin(machine);
  const auto action = machine.on_model_completed(std::move(response), at(0ms));
  const auto& error = expect_action<ErrorEvent>(action).error;
  CHECK(error.category == category);
  CHECK(error.turn_id == turn_id);
  CHECK(error.attempt == 1);
  CHECK(error.provider_request_id == provider_request_id);
}

} // namespace

TEST_CASE("out-of-order tool results produce one ordered result message") {
  auto machine = make_machine();
  begin(machine);
  const auto published = machine.on_model_completed(tool_response({
                                                        tool_call("call-a", "first"),
                                                        tool_call("call-b", "second"),
                                                    }),
                                                    at(0ms));
  REQUIRE(expect_action<PublishToolBatch>(published).calls.size() == 2);

  const auto second =
      machine.on_tool_result(tool_result("call-b", R"({"order":2})", true), at(2ms));
  CHECK_FALSE(second);
  CHECK(machine.phase() == MachinePhase::awaiting_tool);

  const auto first =
      machine.on_tool_result(tool_result("call-a", R"({"order":1})"), at(3ms));
  const auto& issue = expect_action<IssueModelRequest>(first);
  REQUIRE(issue.request->messages.size() == 3);
  const auto& assistant = message_at(issue.request->messages, 1, Role::assistant);
  REQUIRE(assistant.content.size() == 2);
  const auto& results = message_at(issue.request->messages, 2, Role::user);
  REQUIRE(results.content.size() == 2);
  const auto& first_result = std::get<ToolResultBlock>(results.content[0]);
  const auto& second_result = std::get<ToolResultBlock>(results.content[1]);
  CHECK(first_result.tool_call_id == "call-a");
  CHECK(first_result.result.text == R"({"order":1})");
  CHECK_FALSE(first_result.is_error);
  CHECK(second_result.tool_call_id == "call-b");
  CHECK(second_result.result.text == R"({"order":2})");
  CHECK(second_result.is_error);
  CHECK(machine.attempt_count() == 2);
}

TEST_CASE("multi-round completion carries the transactional transcript and totals") {
  auto machine = make_machine();
  begin(machine);

  auto round_one = machine.on_model_completed(tool_response(), at(0ms));
  static_cast<void>(only_tool_call(round_one));
  auto next = machine.on_tool_result(tool_result("call-1", R"({"one":1})"), at(10ms));
  static_cast<void>(expect_action<IssueModelRequest>(next));

  auto second_response = tool_response({tool_call("call-2", "second")});
  second_response.usage = {.input_tokens = 5, .output_tokens = 7};
  auto round_two = machine.on_model_completed(std::move(second_response), at(0ms));
  static_cast<void>(only_tool_call(round_two));
  next = machine.on_tool_result(tool_result("call-2", R"({"two":2})"), at(20ms));
  static_cast<void>(expect_action<IssueModelRequest>(next));

  const auto completed =
      machine.on_model_completed(final_response("finished", 11, 13), at(0ms));
  const auto& commit = expect_action<CompletionEvent>(completed);

  CHECK(commit.attempt_count == 3);
  CHECK(commit.usage.input_tokens == 18);
  CHECK(commit.usage.output_tokens == 23);
  CHECK(commit.finish_reason == harnesscpp::FinishReason::completed);
  CHECK(commit.provider_request_id == "final-request");
  // The user message the turn opened with, then one assistant/results pair per
  // tool round, then the final assistant reply.
  REQUIRE(commit.transcript.size() == 6);
  message_at(commit.transcript, 0, Role::user);
  message_at(commit.transcript, 1, Role::assistant);
  message_at(commit.transcript, 2, Role::user);
  message_at(commit.transcript, 3, Role::assistant);
  message_at(commit.transcript, 4, Role::user);
  const auto& final = message_at(commit.transcript, 5, Role::assistant);
  REQUIRE(final.content.size() == 1);
  CHECK(std::get<TextBlock>(final.content.front()).text == "finished");
}

TEST_CASE("published calls carry their round and batch position") {
  auto machine = make_machine();
  begin(machine);

  // Text between the calls neither dispatches nor takes a batch position.
  const auto round_one =
      machine.on_model_completed(tool_response({
                                     TextBlock{.text = "I will look twice."},
                                     tool_call("call-a", "first"),
                                     TextBlock{.text = "Then compare."},
                                     tool_call("call-b", "second"),
                                 }),
                                 at(0ms));
  const auto& batch = expect_action<PublishToolBatch>(round_one);
  REQUIRE(batch.calls.size() == 2);
  const auto& first = batch.calls[0];
  const auto& second = batch.calls[1];
  CHECK(first.turn_id == turn_id);
  CHECK(first.call.id == "call-a");
  CHECK(first.call.name == "first");
  CHECK(first.round == 1);
  CHECK(first.index == 0);
  CHECK(second.call.id == "call-b");
  CHECK(second.call.name == "second");
  CHECK(second.round == 1);
  CHECK(second.index == 1);
  CHECK(machine.phase() == MachinePhase::awaiting_tool);

  static_cast<void>(machine.on_tool_result(tool_result("call-a", "{}"), at(1ms)));
  const auto issued = machine.on_tool_result(tool_result("call-b", "{}"), at(2ms));
  static_cast<void>(expect_action<IssueModelRequest>(issued));

  const auto round_two = machine.on_model_completed(
      tool_response({tool_call("call-c", "third")}), at(0ms));
  const auto& third = only_tool_call(round_two);
  CHECK(third.round == 2);
  CHECK(third.index == 0);

  const auto next = machine.on_tool_result(tool_result("call-c", "{}"), at(3ms));
  static_cast<void>(expect_action<IssueModelRequest>(next));
  const auto completed = machine.on_model_completed(final_response(), at(0ms));
  const auto& commit = expect_action<CompletionEvent>(completed);
  CHECK(commit.tool_round_count == 2);
  CHECK(commit.tool_call_count == 3);
}

TEST_CASE("tool-round cap fails before publishing any call from excess round") {
  auto tools = tool_policy();
  tools.max_rounds = 1;
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);

  auto first = machine.on_model_completed(tool_response({
                                              tool_call("call-1", "first"),
                                              tool_call("call-1b", "second"),
                                          }),
                                          at(0ms));
  REQUIRE(expect_action<PublishToolBatch>(first).calls.size() == 2);
  auto partial = machine.on_tool_result(tool_result("call-1", "{}"), at(1ms));
  CHECK_FALSE(partial);
  auto issue = machine.on_tool_result(tool_result("call-1b", "{}"), at(2ms));
  static_cast<void>(expect_action<IssueModelRequest>(issue));

  const auto excess = machine.on_model_completed(
      tool_response({tool_call("call-2", "again")}), at(0ms));
  const auto& error = expect_action<ErrorEvent>(excess).error;
  CHECK(error.category == harnesscpp::ErrorCategory::max_tool_rounds);
  CHECK(error.turn_id == turn_id);
  CHECK(error.attempt == 2);
  CHECK(error.provider_request_id == "tool-request");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("tool calls require a tool-use or normal finish") {
  using harnesscpp::FinishReason;

  SECTION("a normal finish with calls starts a round") {
    auto machine = make_machine();
    begin(machine);
    auto response = tool_response();
    response.finish_reason = FinishReason::completed;
    const auto action = machine.on_model_completed(std::move(response), at(0ms));
    CHECK(only_tool_call(action).round == 1);
  }

  SECTION("an unknown finish with calls fails before publishing the batch") {
    auto response = tool_response();
    response.finish_reason = FinishReason::unknown;
    check_rejected_response(std::move(response), harnesscpp::ErrorCategory::protocol);
  }

  SECTION("a tool-use finish without calls is a protocol failure") {
    check_rejected_response(tool_response({TextBlock{.text = "none"}}),
                            harnesscpp::ErrorCategory::protocol);
  }

  SECTION("neither text nor a call is a protocol failure") {
    check_rejected_response(tool_response({TextBlock{}}),
                            harnesscpp::ErrorCategory::protocol);
  }
}

TEST_CASE("complete round-limit policy rejects malformed tool arguments instead of "
          "fabricating empty objects") {
  auto tools = tool_policy();
  tools.max_rounds = 0;
  tools.limit_policy = harnesscpp::ToolRoundLimitPolicy::complete;
  auto machine = make_machine(retry_policy(), tools);
  begin(machine);

  const auto action =
      machine.on_model_completed(tool_response({
                                     tool_call("call-good", "first", R"({"x":1})"),
                                     tool_call("call-bad", "second", "{broken"),
                                 }),
                                 at(0ms));
  const auto& error = expect_action<ErrorEvent>(action).error;
  CHECK(error.category == harnesscpp::ErrorCategory::protocol);
  CHECK(error.message.starts_with("the arguments must be one JSON object: "));
  CHECK(error.provider_request_id == "tool-request");
  CHECK(error.json_location.has_value());
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("assistant responses cannot contain tool results") {
  auto response = final_response();
  response.content = {ToolResultBlock{
      .tool_call_id = "call-1",
      .result = schemacpp::Json{.text = "{}"},
  }};
  check_rejected_response(std::move(response), harnesscpp::ErrorCategory::protocol);
}

TEST_CASE("model completion validates tool call identities") {
  using harnesscpp::ErrorCategory;

  SECTION("call ID must be non-empty") {
    check_rejected_response(tool_response({tool_call("", "lookup")}),
                            ErrorCategory::protocol);
  }

  SECTION("call name must be non-empty") {
    check_rejected_response(tool_response({tool_call("call-1", "")}),
                            ErrorCategory::protocol);
  }

  SECTION("IDs must be unique within a response") {
    check_rejected_response(tool_response({
                                tool_call("duplicate", "one"),
                                tool_call("duplicate", "two"),
                            }),
                            ErrorCategory::protocol);
  }
}

TEST_CASE("a call that streamed no arguments has an empty object") {
  auto machine = make_machine();
  begin(machine);
  const auto action = machine.on_model_completed(
      tool_response({tool_call("call-1", "ping", "")}), at(0ms));
  const auto& event = only_tool_call(action);
  CHECK(event.call.arguments.text == "{}");
  CHECK_FALSE(event.argument_error);
}

TEST_CASE("tool argument byte limit is exact and checked before dispatch") {
  // Count the entire JSON object, including Base64 padding for the two bytes of Hi.
  const std::string json = R"({"data":"SGk="})";
  auto tools = tool_policy();
  tools.max_argument_bytes = json.size();

  SECTION("exact boundary is accepted") {
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", json)}), at(0ms));
    CHECK(only_tool_call(action).call.arguments.text == json);
  }

  SECTION("one byte over is a resource failure") {
    --tools.max_argument_bytes;
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", json)}), at(0ms));
    CHECK(expect_action<ErrorEvent>(action).error.category ==
          harnesscpp::ErrorCategory::resource_limit);
  }
}

TEST_CASE("tool argument byte limit counts the canonical text") {
  auto tools = tool_policy();

  SECTION("a short spelling that canonicalizes past the limit is rejected") {
    // 10 raw bytes, canonically `{"v":1000000000000000}`: 22 bytes.
    tools.max_argument_bytes = 21;
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", R"({"v":1e15})")}), at(0ms));
    CHECK(expect_action<ErrorEvent>(action).error.category ==
          harnesscpp::ErrorCategory::resource_limit);
  }

  SECTION("the same arguments fit a limit of their canonical size") {
    tools.max_argument_bytes = 22;
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", R"({"v":1e15})")}), at(0ms));
    CHECK(only_tool_call(action).call.arguments.text == R"({"v":1000000000000000})");
  }

  SECTION("whitespace past the limit that canonicalizes within it is accepted") {
    tools.max_argument_bytes = 7;
    auto machine = make_machine(retry_policy(), tools);
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", "{ \"a\" : 1 }")}), at(0ms));
    CHECK(only_tool_call(action).call.arguments.text == R"({"a":1})");
  }
}

// An object whose member `a` nests arrays to a total depth of `depth`.
[[nodiscard]] std::string nested_arguments(const std::size_t depth) {
  return "{\"a\":" + std::string(depth - 1, '[') + std::string(depth - 1, ']') + "}";
}

TEST_CASE("tool arguments nest no deeper than a request body can carry them") {
  const auto dispatched = [](const std::size_t depth) {
    auto machine = make_machine();
    begin(machine);
    const auto action = machine.on_model_completed(
        tool_response({tool_call("call-1", "tool", nested_arguments(depth))}), at(0ms));
    return only_tool_call(action);
  };
  const auto deepest = dispatched(251);
  CHECK(deepest.call.arguments.text == nested_arguments(251));
  CHECK_FALSE(deepest.argument_error);

  const auto deeper = dispatched(252);
  CHECK(deeper.call.arguments.text == "{}");
  REQUIRE(deeper.argument_error);
  CHECK(deeper.argument_error->model_message ==
        "the arguments nest arrays and objects too deeply");
}

TEST_CASE("tool-call IDs remain unique across the full turn") {
  auto machine = make_machine();
  begin(machine);
  auto published = machine.on_model_completed(tool_response(), at(0ms));
  static_cast<void>(only_tool_call(published));
  auto issue = machine.on_tool_result(tool_result("call-1", "{}"), at(1ms));
  static_cast<void>(expect_action<IssueModelRequest>(issue));

  const auto duplicate = machine.on_model_completed(tool_response(), at(0ms));
  CHECK(expect_action<ErrorEvent>(duplicate).error.category ==
        harnesscpp::ErrorCategory::protocol);
}

TEST_CASE("framework tool execution failure terminates from awaiting tool") {
  auto machine = make_machine();
  enter_awaiting_tool(machine);

  auto framework_error =
      error(harnesscpp::ErrorCategory::resource_limit, "result too large");
  framework_error.provider_request_id.clear();
  const auto failed = machine.on_host_failure(std::move(framework_error));
  const auto& published = expect_action<ErrorEvent>(failed).error;
  CHECK(published.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(published.message == "result too large");
  CHECK(published.turn_id == turn_id);
  CHECK(published.attempt == 1);
  CHECK(published.provider_request_id == "tool-request");
  CHECK(machine.phase() == MachinePhase::terminal);
}

TEST_CASE("retry caps and elapsed windows reset for each model request") {
  auto retry = retry_policy();
  retry.max_attempts = 2;
  retry.max_elapsed = 500ms;
  auto machine = make_machine(retry);
  begin(machine, 0ms);

  auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(100ms));
  auto wake = machine.on_retry_wake(expect_action<ScheduleRetryWake>(failed).deadline);
  static_cast<void>(expect_action<IssueModelRequest>(wake));
  CHECK(machine.attempt_count() == 2);

  auto published = machine.on_model_completed(tool_response(), at(0ms));
  static_cast<void>(only_tool_call(published));
  auto next = machine.on_tool_result(tool_result("call-1", "{}"), at(10s));
  static_cast<void>(expect_action<IssueModelRequest>(next));
  CHECK(machine.attempt_count() == 3);

  failed = machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network),
                                     at(10'100ms));
  const auto& schedule = expect_action<ScheduleRetryWake>(failed);
  wake = machine.on_retry_wake(schedule.deadline);
  static_cast<void>(expect_action<IssueModelRequest>(wake));
  CHECK(machine.attempt_count() == 4);
}

TEST_CASE("retry attempts reissue one shared request snapshot") {
  auto machine = make_machine();
  const auto first = machine.begin(at(0ms));
  const auto& issued = expect_action<IssueModelRequest>(first);
  const auto* snapshot = issued.request.get();

  const auto failed =
      machine.on_attempt_failed(error(harnesscpp::ErrorCategory::network), at(1ms));
  const auto deadline = expect_action<ScheduleRetryWake>(failed).deadline;
  const auto retry = machine.on_retry_wake(deadline);
  const auto& reissued = expect_action<IssueModelRequest>(retry);

  CHECK(machine.attempt_count() == 2);
  CHECK(reissued.request.get() == snapshot);
}

TEST_CASE("an issued request snapshot never observes later tool-round messages") {
  auto machine = make_machine();
  const auto first = machine.begin(at(0ms));
  // Retaining the snapshot models an attempt still reading it while the tool
  // round appends. Copy-on-write must reseat the machine, not this reader.
  const auto snapshot = expect_action<IssueModelRequest>(first).request;
  REQUIRE(snapshot->messages.size() == 1);

  const auto published = machine.on_model_completed(tool_response(), at(0ms));
  static_cast<void>(only_tool_call(published));
  const auto issued =
      machine.on_tool_result(tool_result("call-1", R"({"ok":true})"), at(1ms));
  const auto& reissued = expect_action<IssueModelRequest>(issued);

  CHECK(snapshot->messages.size() == 1);
  CHECK(reissued.request->messages.size() == 3);
  CHECK(reissued.request.get() != snapshot.get());
}

// The machine keeps one canonicalized copy of each call in the assistant message
// it commits and hands the dispatch its own copy of the same block. Nothing may
// drift between the two: a handler and the history must see identical arguments.
TEST_CASE("dispatched tool calls and the committed transcript carry the same bytes") {
  auto machine = make_machine();
  begin(machine);

  const auto published = machine.on_model_completed(
      tool_response({
          TextBlock{.text = "Looking twice."},
          tool_call("call-a", "first", R"({ "b" : 2, "a" : 1 })"),
          tool_call("call-b", "second", R"({"outer":{ "k" : [1, 2] }})"),
      }),
      at(0ms));
  const auto& batch = expect_action<PublishToolBatch>(published);
  REQUIRE(batch.calls.size() == 2);
  std::vector<ToolCallBlock> dispatched;
  for (const auto& call_event : batch.calls) {
    dispatched.push_back(call_event.call);
  }
  CHECK(dispatched[0].id == "call-a");
  CHECK(dispatched[0].arguments.text == R"({"a":1,"b":2})");
  CHECK(dispatched[1].id == "call-b");

  static_cast<void>(
      machine.on_tool_result(tool_result("call-a", R"({"ok":1})"), at(1ms)));
  const auto issued =
      machine.on_tool_result(tool_result("call-b", R"({"ok":2})"), at(2ms));
  static_cast<void>(expect_action<IssueModelRequest>(issued));
  const auto completed = machine.on_model_completed(final_response(), at(0ms));
  const auto& commit = expect_action<CompletionEvent>(completed);

  const auto& assistant = message_at(commit.transcript, 1, Role::assistant);
  REQUIRE(assistant.content.size() == 3);
  for (const auto& call : dispatched) {
    const auto* committed = find_call(assistant.content, call.id);
    REQUIRE(committed != nullptr);
    CHECK(committed->name == call.name);
    CHECK(committed->arguments.text == call.arguments.text);
  }
}

// The pending round holds call IDs, not the blocks themselves, so matching a
// result must depend on the ID alone: two calls that differ only by ID stay
// distinct, and an ID from a finished round is unknown to the current one.
TEST_CASE("tool results are matched by call ID alone") {
  auto machine = make_machine();
  begin(machine);
  const auto published =
      machine.on_model_completed(tool_response({
                                     tool_call("call-a", "lookup", R"({"x":1})"),
                                     tool_call("call-b", "lookup", R"({"x":1})"),
                                 }),
                                 at(0ms));
  REQUIRE(expect_action<PublishToolBatch>(published).calls.size() == 2);

  const auto unknown = machine.on_tool_result(tool_result("call-c", "{}"), at(1ms));
  CHECK_FALSE(unknown);

  const auto accepted =
      machine.on_tool_result(tool_result("call-b", R"({"got":"b"})"), at(1ms));
  CHECK_FALSE(accepted);
  const auto duplicate =
      machine.on_tool_result(tool_result("call-b", R"({"got":"again"})"), at(2ms));
  CHECK_FALSE(duplicate);

  const auto issued =
      machine.on_tool_result(tool_result("call-a", R"({"got":"a"})"), at(2ms));
  const auto& issue = expect_action<IssueModelRequest>(issued);
  const auto& results = message_at(issue.request->messages, 2, Role::user);
  REQUIRE(results.content.size() == 2);
  CHECK(std::get<ToolResultBlock>(results.content[0]).result.text == R"({"got":"a"})");
  CHECK(std::get<ToolResultBlock>(results.content[1]).result.text == R"({"got":"b"})");

  const auto round_two = machine.on_model_completed(
      tool_response({tool_call("call-d", "lookup")}), at(0ms));
  static_cast<void>(only_tool_call(round_two));
  const auto stale = machine.on_tool_result(tool_result("call-a", "{}"), at(3ms));
  CHECK_FALSE(stale);
  CHECK(machine.phase() == MachinePhase::awaiting_tool);
}
