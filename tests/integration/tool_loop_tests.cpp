#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace harnesscpp::test_support;

namespace {

const std::string two_tool_stream = anthropic_tool_stream({
    {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":1})"},
    {.id = "call-b", .name = "second_tool", .arguments = R"({"ordinal":2})"},
});

const std::string final_stream =
    anthropic_text_stream("all done", "msg_final", {}, 7, 5);

[[nodiscard]] harnesscpp::ToolDefinition ordinal_tool_definition(std::string name) {
  return {
      .name = std::move(name),
      .description = "Accepts an explicit ordinal",
      .input_schema =
          {
              .text =
                  R"({"type":"object","properties":{"ordinal":{"type":"integer"}},"required":["ordinal"],"additionalProperties":false})",
          },
  };
}

// Two tool calls whose long names push the batch past a tightened event-queue
// budget.
[[nodiscard]] std::string large_tool_batch_stream(const std::string_view first,
                                                  const std::string_view second) {
  return anthropic_tool_stream({
      {.id = "call-a", .name = first},
      {.id = "call-b", .name = second},
  });
}

// The ordinal tools, reflected with a constraint and with a validator.
struct BoundedOrdinal {
  [[= schemacpp::range{.max = 0}]] std::int32_t ordinal;
};

[[nodiscard]] schemacpp::Status odd_ordinal(const std::int32_t& ordinal) {
  if (ordinal % 2 != 0) {
    return {};
  }
  return schemacpp::fail("must be odd", "even ordinals are reserved");
}

struct CheckedOrdinal {
  [[= schemacpp::check<&odd_ordinal>]] std::int32_t ordinal;
};

[[nodiscard]] std::size_t count_occurrences(const std::string& text,
                                            const std::string_view needle) {
  std::size_t total = 0;
  for (auto position = text.find(needle); position != std::string::npos;
       position = text.find(needle, position + needle.size())) {
    ++total;
  }
  return total;
}

void require_order(const std::string& text, const std::string_view first,
                   const std::string_view second) {
  const auto first_position = text.find(first);
  const auto second_position = text.find(second);
  REQUIRE(first_position != std::string::npos);
  REQUIRE(second_position != std::string::npos);
  CHECK(first_position < second_position);
}

} // namespace

TEST_CASE("two-tool turn snapshots tools, resends results, and commits atomically") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request"),
                      scripted_response(final_stream, "final-request")});
  auto& server = fixture.server;
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::vector<std::string> timeline;
  std::vector<std::thread::id> callback_threads;
  std::vector<harnesscpp::ToolCall> observed;
  std::string first_arguments;
  std::string second_arguments;
  harnesscpp::TurnId first_context_turn{};
  std::string first_context_call_id;
  std::string first_context_tool_name;
  std::uint32_t first_context_round{};
  std::uint32_t first_context_index{};
  bool reentrant_registration_succeeded = false;

  // The contextual overload: the handler learns which call it is servicing
  // before the observer is told anything about it.
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&](const harnesscpp::ToolCallContext& context,
          schemacpp::Json arguments) -> harnesscpp::Result<schemacpp::Json> {
        timeline.emplace_back("handler:first");
        callback_threads.push_back(std::this_thread::get_id());
        first_arguments = std::move(arguments.text);
        // The context's views borrow from the call block being
        // dispatched, so only owning copies survive past this
        // frame.
        first_context_turn = context.turn_id;
        first_context_call_id = std::string{context.call_id};
        first_context_tool_name = std::string{context.tool_name};
        first_context_round = context.round;
        first_context_index = context.index;
        reentrant_registration_succeeded = static_cast<bool>(
            harness.tools().add_dynamic(ordinal_tool_definition("reentrant_tool"),
                                        static_handler(R"({"handled":"reentrant"})")));
        return schemacpp::Json{.text = R"({"handled":"first"})"};
      }));
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("second_tool"),
      [&](schemacpp::Json arguments) -> harnesscpp::Result<schemacpp::Json> {
        timeline.emplace_back("handler:second");
        callback_threads.push_back(std::this_thread::get_id());
        second_arguments = std::move(arguments.text);
        return schemacpp::Json{.text = R"({"handled":"second"})"};
      }));

  std::optional<harnesscpp::Completion> completion;
  auto turn_result =
      harness.send(conversation, "Run both tools",
                   {
                       .on_tool_call =
                           [&](const harnesscpp::ToolCall& call) {
                             timeline.push_back("observer:" + call.name);
                             callback_threads.push_back(std::this_thread::get_id());
                             observed.push_back(harnesscpp::ToolCall{
                                 .turn_id = call.turn_id,
                                 .id = call.id,
                                 .name = call.name,
                                 .arguments = call.arguments,
                                 .result = call.result,
                                 .is_error = call.is_error,
                                 .round = call.round,
                                 .index = call.index,
                             });
                           },
                       .on_finished =
                           [&](harnesscpp::Result<harnesscpp::Completion> finished) {
                             REQUIRE(finished);
                             completion = std::move(*finished);
                           },
                   });
  REQUIRE(turn_result);

  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("after_send_tool"),
                                      static_handler(R"({"handled":"after-send"})")));

  CHECK(conversation.empty());
  REQUIRE(pump_one_until(harness, [&] { return timeline.size() >= 2; }));
  CHECK(timeline == std::vector<std::string>{"handler:first", "observer:first_tool"});
  CHECK(conversation.empty());
  REQUIRE(pump_one_until(harness, [&] { return timeline.size() >= 4; }));
  CHECK(timeline == std::vector<std::string>{
                        "handler:first",
                        "observer:first_tool",
                        "handler:second",
                        "observer:second_tool",
                    });
  CHECK(conversation.empty());
  REQUIRE(pump_until(harness, [&] { return completion.has_value(); }));

  CHECK(first_arguments == R"({"ordinal":1})");
  CHECK(second_arguments == R"({"ordinal":2})");

  REQUIRE(observed.size() == 2);
  CHECK(observed[0].id == "call-a");
  CHECK(observed[0].name == "first_tool");
  CHECK(observed[0].arguments.text == R"({"ordinal":1})");
  CHECK(observed[0].result.text == R"({"handled":"first"})");
  CHECK_FALSE(observed[0].is_error);
  CHECK(observed[0].round == 1);
  CHECK(observed[0].index == 0);
  // The handler and the observer describe the same call.
  CHECK(first_context_call_id == observed[0].id);
  CHECK(first_context_tool_name == observed[0].name);
  CHECK(first_context_turn == observed[0].turn_id);
  CHECK(first_context_round == observed[0].round);
  CHECK(first_context_index == observed[0].index);
  CHECK(observed[1].id == "call-b");
  CHECK(observed[1].name == "second_tool");
  CHECK(observed[1].arguments.text == R"({"ordinal":2})");
  CHECK(observed[1].result.text == R"({"handled":"second"})");
  CHECK_FALSE(observed[1].is_error);
  CHECK(observed[1].round == 1);
  CHECK(observed[1].index == 1);
  CHECK(reentrant_registration_succeeded);
  CHECK(harness.tools().size() == 4);
  for (const auto callback_thread : callback_threads) {
    CHECK(callback_thread == std::this_thread::get_id());
  }

  REQUIRE(completion);
  CHECK(completion->text == "all done");
  CHECK(completion->usage.input_tokens == 10);
  CHECK(completion->usage.output_tokens == 7);
  CHECK(completion->attempt_count == 2);
  CHECK(completion->finish_reason == harnesscpp::FinishReason::completed);
  CHECK(completion->tool_round_count == 1);
  CHECK(completion->tool_call_count == 2);
  CHECK(conversation.message_count() == 4);
  auto serialized = conversation.to_json();
  REQUIRE(serialized);
  CHECK(
      serialized->text ==
      R"({"messages":[{"content":[{"text":"Run both tools","type":"text"}],"role":"user"},{"content":[{"arguments":{"ordinal":1},"id":"call-a","name":"first_tool","type":"tool_call"},{"arguments":{"ordinal":2},"id":"call-b","name":"second_tool","type":"tool_call"}],"role":"assistant"},{"content":[{"is_error":false,"result":{"handled":"first"},"tool_call_id":"call-a","type":"tool_result"},{"is_error":false,"result":{"handled":"second"},"tool_call_id":"call-b","type":"tool_result"}],"role":"user"},{"content":[{"text":"all done","type":"text"}],"role":"assistant"}],"system_prompt":"","version":1})");

  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 2);
  const auto& initial_body = recorded[0].body;
  const auto& resend_body = recorded[1].body;
  CHECK(initial_body.find(R"("input_schema")") != std::string::npos);
  CHECK(initial_body.find(R"("properties":{"ordinal":{"type":"integer"}})") !=
        std::string::npos);
  CHECK(initial_body.find(R"("required":["ordinal"])") != std::string::npos);
  CHECK(initial_body.find(R"("additionalProperties":false)") != std::string::npos);
  require_order(initial_body, "first_tool", "second_tool");

  for (const auto* body : {&initial_body, &resend_body}) {
    CHECK(body->find("after_send_tool") == std::string::npos);
    CHECK(body->find("reentrant_tool") == std::string::npos);
  }
  CHECK(resend_body.find(R"("type":"tool_use")") != std::string::npos);
  CHECK(resend_body.find(R"("type":"tool_result")") != std::string::npos);
  require_order(resend_body, R"("id":"call-a")", R"("id":"call-b")");
  require_order(resend_body, R"("tool_use_id":"call-a")", R"("tool_use_id":"call-b")");
  require_order(resend_body, R"({\"handled\":\"first\"})",
                R"({\"handled\":\"second\"})");
}

TEST_CASE("a failing tool handler reaches the observer as an error result") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request"),
                      scripted_response(final_stream, "final-request")});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return std::unexpected(harnesscpp::Error{
            .category = harnesscpp::ErrorCategory::tool,
            .message = "handler said no",
        });
      }));
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("second_tool"),
                                      static_handler(R"({"handled":"second"})")));

  std::vector<harnesscpp::ToolCall> observed;
  bool finished = false;
  auto turn_result = harness.send(
      conversation, "Run both tools",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(harnesscpp::ToolCall{
                    .turn_id = call.turn_id,
                    .id = call.id,
                    .name = call.name,
                    .arguments = call.arguments,
                    .result = call.result,
                    .is_error = call.is_error,
                    .error = call.error,
                });
              },
          .on_finished =
              [&finished](harnesscpp::Result<harnesscpp::Completion> outcome) {
                finished = outcome.has_value();
              },
      });
  REQUIRE(turn_result);
  REQUIRE(pump_until(harness, [&finished] { return finished; }));

  REQUIRE(observed.size() == 2);
  CHECK(observed[0].name == "first_tool");
  CHECK(observed[0].is_error);
  CHECK(observed[0].result.text == R"({"error":"tool handler returned an error"})");
  // The observer is given the handler's own error, which the model is not.
  REQUIRE(observed[0].error);
  CHECK(observed[0].error->message == "handler said no");
  CHECK(observed[0].error->issues.empty());
  CHECK(observed[1].name == "second_tool");
  CHECK_FALSE(observed[1].is_error);
  CHECK(observed[1].result.text == R"({"handled":"second"})");
  CHECK_FALSE(observed[1].error);
}

TEST_CASE("arguments no handler can be given go back to the model") {
  const auto anthropic = GENERATE(true, false);
  const std::initializer_list<harnesscpp::testing::ToolUseBlock> calls{
      {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":)"},
      {.id = "call-b", .name = "first_tool", .arguments = R"({"ordinal":2})"},
      {.id = "call-c", .name = "first_tool", .arguments = R"(["hidden"])"},
      {.id = "call-d",
       .name = "first_tool",
       .arguments = R"({"hidden":1,"hidd\u0065n":2})"},
  };
  auto config = test_config();
  if (!anthropic) {
    config.dialect = harnesscpp::ProviderDialect::openai_compatible;
  }
  auto fixture = make_harness_fixture(
      config,
      {scripted_response(anthropic ? anthropic_tool_stream(calls)
                                   : openai_tool_stream(calls)),
       scripted_response(anthropic ? final_stream : openai_text_stream("all done"))});

  std::vector<std::string> handled;
  REQUIRE(fixture.harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&handled](schemacpp::Json arguments) -> harnesscpp::Result<schemacpp::Json> {
        handled.push_back(arguments.text);
        return schemacpp::Json{.text = "true"};
      }));

  std::vector<std::string> requested;
  std::vector<std::string> arguments;
  std::vector<std::string> results;
  std::vector<bool> reported;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  REQUIRE(fixture.harness.send(
      fixture.conversation, "Run the tool",
      {
          .on_tool_request = [&](const harnesscpp::ToolRequest& request)
              -> std::optional<harnesscpp::ToolRejection> {
            requested.emplace_back(request.context.call_id);
            return std::nullopt;
          },
          .on_tool_call =
              [&](const harnesscpp::ToolCall& call) {
                arguments.push_back(call.arguments.text);
                results.push_back(call.result.text);
                reported.push_back(
                    call.is_error && call.error &&
                    call.error->category == harnesscpp::ErrorCategory::tool &&
                    call.error->tool_stage == schemacpp::ErrorStage::arguments);
              },
          .on_finished = [&](auto result) { finished = std::move(result); },
      }));
  REQUIRE(pump_until(fixture.harness, [&] { return finished.has_value(); }));

  REQUIRE(*finished);
  CHECK((*finished)->text == "all done");
  CHECK((*finished)->tool_round_count == 1);
  CHECK((*finished)->tool_call_count == 4);
  CHECK((*finished)->rejected_tool_call_count == 0);
  // The valid call in the batch runs, and only that one asks for admission.
  CHECK(requested == std::vector<std::string>{"call-b"});
  CHECK(handled == std::vector<std::string>{R"({"ordinal":2})"});
  CHECK(arguments == std::vector<std::string>{"{}", R"({"ordinal":2})", "{}", "{}"});
  CHECK(reported == std::vector<bool>{true, false, true, true});
  // Each result says where the problem is and repeats none of the model's text.
  REQUIRE(results.size() == 4);
  CHECK(results[0].starts_with(R"({"error":"the arguments must be one JSON object: )"));
  CHECK(results[0].contains("at line 1, column 12"));
  CHECK(results[2] == R"({"error":"the arguments must be one JSON object"})");
  CHECK(
      results[3] ==
      R"({"error":"the arguments must be one JSON object: duplicate object key at line 1, column 13"})");

  // The committed calls hold an object, so the next request and a restore accept them.
  const auto resend = fixture.server.requests().back().body;
  CHECK(resend.contains(schemacpp::escape_json_string(results[3])));
  CHECK_FALSE(resend.contains("hidden"));
  CHECK(harnesscpp::Conversation::from_json(unwrap(fixture.conversation.to_json())));
}

TEST_CASE("an unknown tool with malformed arguments reports unknown tool") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(anthropic_tool_stream(
                          {{.id = "call-a", .name = "ghost", .arguments = "{broken"}})),
                      scripted_response(final_stream)});
  REQUIRE(fixture.harness.tools().add_dynamic(ordinal_tool_definition("first_tool"),
                                              static_handler("true")));

  bool admission_called = false;
  std::optional<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  REQUIRE(fixture.harness.send(
      fixture.conversation, "Call ghost",
      {
          .on_tool_request = [&](const harnesscpp::ToolRequest&)
              -> std::optional<harnesscpp::ToolRejection> {
            admission_called = true;
            return std::nullopt;
          },
          .on_tool_call = [&](const harnesscpp::ToolCall& call) { observed = call; },
          .on_finished = [&](auto result) { finished = std::move(result); },
      }));
  REQUIRE(pump_until(fixture.harness, [&] { return finished.has_value(); }));

  REQUIRE(*finished);
  CHECK_FALSE(admission_called);
  REQUIRE(observed);
  CHECK(observed->is_error);
  CHECK_FALSE(observed->error.has_value());
  CHECK(observed->result.text ==
        R"({"error":"unknown tool \"ghost\"; known tools: first_tool"})");
}

TEST_CASE("the model reads a string result as its text") {
  const auto anthropic = GENERATE(true, false);
  const std::initializer_list<harnesscpp::testing::ToolUseBlock> calls{
      {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":1})"}};
  auto config = test_config();
  if (!anthropic) {
    config.dialect = harnesscpp::ProviderDialect::openai_compatible;
  }
  auto fixture = make_harness_fixture(
      config,
      {scripted_response(anthropic ? anthropic_tool_stream(calls)
                                   : openai_tool_stream(calls)),
       scripted_response(anthropic ? final_stream : openai_text_stream("all done"))});
  constexpr std::string_view stored = R"("a \"quoted\"\nword")";
  REQUIRE(fixture.harness.tools().add_dynamic(ordinal_tool_definition("first_tool"),
                                              static_handler(std::string{stored})));

  REQUIRE(fixture.harness.send_and_wait(fixture.conversation, "Run the tool"));

  const auto resend = schemacpp::JsonView::parse(fixture.server.requests().back().body);
  REQUIRE(resend);
  const auto content = resend->at_pointer(anthropic ? "/messages/2/content/0/content"
                                                    : "/messages/2/content");
  REQUIRE(content);
  CHECK(content->string().value() == "a \"quoted\"\nword");
  // The history keeps the result as the tool returned it.
  const auto& result = fixture.conversation.messages()[2].content.front();
  CHECK(std::get<harnesscpp::ToolResultBlock>(result).result.text == stored);
}

TEST_CASE("constraint and validator rejections reach the observer as issues") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request"),
                      scripted_response(final_stream, "final-request")});
  auto& harness = fixture.harness;
  std::size_t handler_calls = 0;
  REQUIRE(harness.tools().add<BoundedOrdinal>(
      {.name = "first_tool", .description = "Accepts no ordinal above zero"},
      [&handler_calls](BoundedOrdinal) { ++handler_calls; }));
  REQUIRE(harness.tools().add<CheckedOrdinal>(
      {.name = "second_tool", .description = "Accepts an odd ordinal"},
      [&handler_calls](CheckedOrdinal) { ++handler_calls; }));

  std::vector<harnesscpp::ToolCall> observed;
  bool finished = false;
  REQUIRE(harness.send(
      fixture.conversation, "Run both tools",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(call);
              },
          .on_finished =
              [&finished](harnesscpp::Result<harnesscpp::Completion> outcome) {
                finished = outcome.has_value();
              },
      }));
  REQUIRE(pump_until(harness, [&finished] { return finished; }));

  CHECK(handler_calls == 0);
  REQUIRE(observed.size() == 2);
  for (const auto& call : observed) {
    CHECK(call.is_error);
    REQUIRE(call.error);
    CHECK(call.error->category == harnesscpp::ErrorCategory::tool);
    CHECK(call.error->tool_stage == schemacpp::ErrorStage::arguments);
    CHECK_FALSE(call.error->issues_truncated);
    REQUIRE(call.error->issues.size() == 1);
    CHECK(call.error->issues[0].path ==
          std::vector<schemacpp::PathSegment>{std::string{"ordinal"}});
  }
  CHECK(observed[0].result.text == R"({"error":"$.ordinal must be at most 0"})");
  CHECK(observed[0].error->issues[0].kind == schemacpp::IssueKind::violated_constraint);
  CHECK(observed[0].error->issues[0].reason == "must be at most 0");
  // A validator's host text goes to the observer only; the model reads its own.
  CHECK(observed[1].result.text == R"({"error":"$.ordinal must be odd"})");
  CHECK(observed[1].error->issues[0].kind == schemacpp::IssueKind::failed_check);
  CHECK(observed[1].error->message == "$.ordinal even ordinals are reserved");

  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(requests[0].body.find(R"("maximum":0)") != std::string::npos);
  CHECK(requests[1].body.find("$.ordinal must be odd") != std::string::npos);
  CHECK(requests[1].body.find("reserved") == std::string::npos);
}

TEST_CASE("another turn's request goes out during a tool round") {
  auto config = test_config();
  // One slot: the second request can only go out if a tool round holds none.
  config.limits.max_concurrent_requests = 1;
  auto fixture =
      make_harness_fixture(config, {scripted_response(two_tool_stream, "tool-request"),
                                    scripted_response(final_stream, "other-request"),
                                    scripted_response(final_stream, "final-request")});
  auto& [server, harness, first_conversation] = fixture;
  bool overlapped = false;
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&](const schemacpp::Json&) -> harnesscpp::Result<schemacpp::Json> {
        overlapped = server.wait_for_request(2);
        return schemacpp::Json{.text = "{}"};
      }));
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("second_tool"),
                                      static_handler("{}")));

  auto second_conversation = harnesscpp::Conversation::create();
  bool first_completed = false;
  bool second_completed = false;
  auto first_turn = harness.send(
      first_conversation, "turn with tools",
      {
          .on_finished =
              [&first_completed](harnesscpp::Result<harnesscpp::Completion> finished) {
                first_completed = finished.has_value();
              },
      });
  auto second_turn = harness.send(
      second_conversation, "other turn",
      {
          .on_finished =
              [&second_completed](harnesscpp::Result<harnesscpp::Completion> finished) {
                second_completed = finished.has_value();
              },
      });
  REQUIRE(first_turn);
  REQUIRE(second_turn);
  REQUIRE(pump_until(harness, [&] { return first_completed && second_completed; }));

  CHECK(overlapped);
  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 3);
  CHECK(recorded[0].body.find("turn with tools") != std::string::npos);
  CHECK(recorded[1].body.find("other turn") != std::string::npos);
  CHECK(recorded[1].body.find("call-a") == std::string::npos);
  CHECK(recorded[2].body.find(R"("tool_use_id":"call-a")") != std::string::npos);
  CHECK(first_conversation.message_count() == 4);
  CHECK(second_conversation.message_count() == 2);
}

TEST_CASE("tool call batches fail atomically at the event queue boundary") {
  const std::string first_name(1024, 'a');
  const std::string second_name(1024, 'b');
  auto config = test_config();
  config.limits.max_queued_event_bytes_per_turn = 4096;
  auto fixture = make_harness_fixture(
      config, {scripted_response(large_tool_batch_stream(first_name, second_name),
                                 "tool-request")});
  auto& server = fixture.server;
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;
  std::size_t handler_calls = 0;
  const auto handler =
      [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
    ++handler_calls;
    return schemacpp::Json{.text = "{}"};
  };
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition(first_name), handler));
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition(second_name), handler));
  const auto completion = harness.send_and_wait(conversation, "run an oversized batch");

  REQUIRE_FALSE(completion);
  CHECK(completion.error().category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(handler_calls == 0);
  CHECK(conversation.empty());
  CHECK(server.requests().size() == 1);
}

TEST_CASE("malformed tool-call diagnostics count toward the event queue limit") {
  auto config = test_config();
  config.limits.max_queued_event_bytes_per_turn = 4096;
  // 16 short malformed calls plus a valid sibling: call blocks total ~200 B, while
  // their argument_error diagnostics exceed the 2048 B non-terminal queue budget.
  const auto stream = anthropic_tool_stream({
      {.id = "b00", .name = "sibling", .arguments = "{broken"},
      {.id = "b01", .name = "sibling", .arguments = "{broken"},
      {.id = "b02", .name = "sibling", .arguments = "{broken"},
      {.id = "b03", .name = "sibling", .arguments = "{broken"},
      {.id = "b04", .name = "sibling", .arguments = "{broken"},
      {.id = "b05", .name = "sibling", .arguments = "{broken"},
      {.id = "b06", .name = "sibling", .arguments = "{broken"},
      {.id = "b07", .name = "sibling", .arguments = "{broken"},
      {.id = "b08", .name = "sibling", .arguments = "{broken"},
      {.id = "b09", .name = "sibling", .arguments = "{broken"},
      {.id = "b10", .name = "sibling", .arguments = "{broken"},
      {.id = "b11", .name = "sibling", .arguments = "{broken"},
      {.id = "b12", .name = "sibling", .arguments = "{broken"},
      {.id = "b13", .name = "sibling", .arguments = "{broken"},
      {.id = "b14", .name = "sibling", .arguments = "{broken"},
      {.id = "b15", .name = "sibling", .arguments = "{broken"},
      {.id = "valid", .name = "sibling", .arguments = R"({"ordinal":1})"},
  });
  auto fixture =
      make_harness_fixture(config, {scripted_response(stream, "tool-request")});

  std::size_t handler_calls = 0;
  REQUIRE(fixture.harness.tools().add_dynamic(
      ordinal_tool_definition("sibling"),
      [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++handler_calls;
        return schemacpp::Json{.text = "{}"};
      }));

  const auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "run malformed batch");
  REQUIRE_FALSE(completion);
  CHECK(completion.error().category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(handler_calls == 0);
  CHECK(fixture.conversation.empty());
  CHECK(fixture.server.requests().size() == 1);
}

// A tool result may be far larger than the per-turn event budget. The machine
// reserves the whole exchange against the Conversation limit before resending
// it, so the completion that hands that exchange to the host is not charged a
// second time at the queue boundary. The budget is at its minimum, so a small
// request body can carry a result four times larger.
TEST_CASE("a tool result larger than the queue limit still completes when it fits "
          "the Conversation limit") {
  auto config = test_config();
  config.limits.max_queued_event_bytes_per_turn = 4096;
  const std::string large_result = "\"" + std::string(16 * 1024, 'x') + "\"";
  auto fixture = make_harness_fixture(
      config,
      {scripted_response(anthropic_tool_stream(
                             {{.id = "call-1", .name = "large", .arguments = "{}"}}),
                         "tool-request"),
       scripted_response(anthropic_text_stream("done"), "final-request")});
  REQUIRE(fixture.harness.tools().add_dynamic(
      harnesscpp::ToolDefinition{
          .name = "large",
          .description = "Returns a result larger than the event queue limit",
          .input_schema = {.text = "{}"},
      },
      [&large_result](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return schemacpp::Json{.text = large_result};
      }));

  auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "return a large result");

  REQUIRE(completion);
  CHECK(completion->text == "done");
  CHECK(fixture.server.requests().size() == 2);
  CHECK(fixture.conversation.message_count() == 4);
}

TEST_CASE("Harness destruction stops a worker awaiting an app-thread tool result") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request")});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;
  std::size_t handler_calls = 0;
  const auto handler =
      [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
    ++handler_calls;
    return schemacpp::Json{.text = "{}"};
  };
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("first_tool"), handler));
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("second_tool"), handler));
  std::size_t callbacks = 0;
  auto turn = harness.send(
      conversation, "destroy during app-thread tool wait",
      {
          .on_tool_call = [&callbacks](const harnesscpp::ToolCall&) { ++callbacks; },
          .on_finished =
              [&callbacks](harnesscpp::Result<harnesscpp::Completion>) { ++callbacks; },
      });
  REQUIRE(turn);

  // An update that delivers nothing still reports the queued tool calls.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  bool tool_calls_pending = false;
  while (!tool_calls_pending && std::chrono::steady_clock::now() < deadline) {
    tool_calls_pending = harness.update({.max_callbacks = 0}).events_remaining == 2;
    std::this_thread::yield();
  }
  REQUIRE(tool_calls_pending);

  auto owned = std::optional<harnesscpp::Harness>{std::move(harness)};
  owned.reset();

  CHECK(handler_calls == 0);
  CHECK(callbacks == 0);
  CHECK(conversation.empty());
}

TEST_CASE("a tool handler that disconnects suppresses its own observer") {
  auto fixture = make_harness_fixture(
      test_config(),
      {scripted_response(
           anthropic_tool_stream(
               {{.id = "call-1", .name = "disconnect_me", .arguments = "{}"}}),
           "tool-request"),
       scripted_response(anthropic_text_stream("done"), "final-request")});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::optional<harnesscpp::Turn> turn;
  bool disconnect_reported = false;
  std::size_t observer_calls = 0;
  REQUIRE(harness.tools().add_dynamic(
      harnesscpp::ToolDefinition{
          .name = "disconnect_me",
          .description = "Disconnects the turn from inside its own handler",
          .input_schema = {.text = R"({"type":"object"})"},
      },
      [&turn,
       &disconnect_reported](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        disconnect_reported = turn->disconnect();
        return schemacpp::Json{.text = R"({"handled":true})"};
      }));

  turn = unwrap(harness.send(
      conversation, "Disconnect from the handler",
      {
          .on_tool_call =
              [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
      }));
  REQUIRE(pump_until(harness, [&turn] { return turn->finished(); }));

  CHECK(disconnect_reported);
  CHECK(observer_calls == 0);
  // Disconnecting stops delivery only; the tool loop still ran to completion.
  CHECK(conversation.message_count() == 4);
}

TEST_CASE("the per-turn call limit counts across rounds and admits exactly its bound") {
  auto config = test_config();
  config.max_tool_calls_per_turn = 2;
  // The first round spends the whole budget in one batch; the second round's lone
  // call is the third of the turn, so it is refused even though its round is new.
  const auto second_round = anthropic_tool_stream(
      {
          {.id = "call-c", .name = "first_tool", .arguments = R"({"ordinal":3})"},
      },
      "msg_second_round");
  auto fixture = make_harness_fixture(
      config, {scripted_response(two_tool_stream, "first-round-request"),
               scripted_response(second_round, "second-round-request"),
               scripted_response(final_stream, "final-request")});
  auto& server = fixture.server;
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::size_t first_calls = 0;
  std::size_t second_calls = 0;
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&first_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++first_calls;
        return schemacpp::Json{.text = R"({"handled":"first"})"};
      }));
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("second_tool"),
      [&second_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++second_calls;
        return schemacpp::Json{.text = R"({"handled":"second"})"};
      }));

  std::vector<bool> observed_errors;
  std::vector<std::uint32_t> observed_rounds;
  std::optional<harnesscpp::Completion> completion;
  REQUIRE(harness.send(
      conversation, "Run the tools",
      {
          .on_tool_call =
              [&](const harnesscpp::ToolCall& call) {
                observed_errors.push_back(call.is_error);
                observed_rounds.push_back(call.round);
              },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> finished) {
                REQUIRE(finished);
                completion = std::move(*finished);
              },
      }));
  REQUIRE(pump_until(harness, [&completion] { return completion.has_value(); }));

  // Both calls at the bound ran; only the one past it was refused.
  CHECK(first_calls == 1);
  CHECK(second_calls == 1);
  CHECK(observed_errors == std::vector<bool>{false, false, true});
  CHECK(observed_rounds == std::vector<std::uint32_t>{1, 1, 2});
  REQUIRE(completion);
  CHECK(completion->text == "all done");
  CHECK(completion->tool_round_count == 2);
  CHECK(completion->tool_call_count == 3);
  CHECK(completion->rejected_tool_call_count == 1);

  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 3);
  CHECK(recorded[0].body.find("tool_choice") == std::string::npos);
  // Round 1 spent the whole budget, so follow-up requests disable tools on the
  // wire while keeping the tool declarations intact for conversation history.
  CHECK(recorded[1].body.find(R"("tool_choice":{"type":"none"})") != std::string::npos);
  CHECK(recorded[1].body.find(R"("tools":[)") != std::string::npos);
  CHECK(recorded[1].body.find("tool call limit for this turn reached") ==
        std::string::npos);
  // The scripted server ignored tool_choice none, so the runtime backstop refused
  // the third call and the next follow-up still disables tools on the wire.
  CHECK(recorded[2].body.find(R"("tool_choice":{"type":"none"})") != std::string::npos);
  CHECK(recorded[2].body.find(R"("tools":[)") != std::string::npos);
  CHECK(
      recorded[2].body.find(
          R"({\"error\":\"tool call limit for this turn reached; respond without calling tools\"})") !=
      std::string::npos);
}

TEST_CASE("follow-up requests disable tools on the wire once max_tool_calls_per_turn "
          "is reached") {
  const auto dialect = GENERATE(harnesscpp::ProviderDialect::anthropic,
                                harnesscpp::ProviderDialect::openai_compatible);
  const auto is_anthropic = dialect == harnesscpp::ProviderDialect::anthropic;
  auto config = test_config();
  config.dialect = dialect;
  config.max_tool_calls_per_turn = 2;

  const auto tool_stream = [is_anthropic](const std::string_view call_id,
                                          const std::string_view args,
                                          const std::string_view msg_id) {
    const harnesscpp::testing::ToolUseBlock block{
        .id = call_id, .name = "first_tool", .arguments = args};
    return is_anthropic ? anthropic_tool_stream({block}, msg_id)
                        : openai_tool_stream({block}, msg_id);
  };
  const auto text_stream =
      is_anthropic ? anthropic_text_stream("all done", "msg_final", {}, 7, 5)
                   : openai_text_stream("all done", "chatcmpl-final");

  auto fixture = make_harness_fixture(
      std::move(config),
      {scripted_response(tool_stream("call-a", R"({"ordinal":1})", "msg_first"),
                         "first-round-request"),
       scripted_response(tool_stream("call-b", R"({"ordinal":2})", "msg_second"),
                         "second-round-request"),
       scripted_response(text_stream, "final-request")});
  REQUIRE(fixture.harness.tools().add_dynamic(ordinal_tool_definition("first_tool"),
                                              static_handler(R"({"ok":true})")));

  const auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "Use the tool twice");
  REQUIRE(completion);
  CHECK(completion->text == "all done");
  CHECK(completion->tool_call_count == 2);
  CHECK(completion->rejected_tool_call_count == 0);

  const auto recorded = fixture.server.requests();
  REQUIRE(recorded.size() == 3);
  CHECK(recorded[0].body.find("tool_choice") == std::string::npos);
  // Still under budget (1 of 2) after round 1.
  CHECK(recorded[1].body.find("tool_choice") == std::string::npos);
  // Budget exhausted (2 of 2) after round 2.
  const std::string_view expected_choice =
      is_anthropic ? R"("tool_choice":{"type":"none"})" : R"("tool_choice":"none")";
  CHECK(recorded[2].body.find(expected_choice) != std::string::npos);
  CHECK(recorded[2].body.find(R"("tools":[)") != std::string::npos);
}

TEST_CASE("an admission hook's refusal text reaches the model on the wire") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request"),
                      scripted_response(final_stream, "final-request")});
  auto& server = fixture.server;
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::size_t second_calls = 0;
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("first_tool"),
                                      static_handler(R"({"handled":"first"})")));
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("second_tool"),
      [&second_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++second_calls;
        return schemacpp::Json{.text = R"({"handled":"second"})"};
      }));

  // The "accept this result, then stop" pattern: a host flag the hook consults,
  // so the turn completes and commits instead of rolling back.
  bool stop_dispatching = false;
  std::optional<harnesscpp::Completion> completion;
  REQUIRE(harness.send(
      conversation, "Run both tools",
      {
          .on_tool_request = [&stop_dispatching](const harnesscpp::ToolRequest& request)
              -> std::optional<harnesscpp::ToolRejection> {
            if (!stop_dispatching) {
              return std::nullopt;
            }
            return harnesscpp::ToolRejection{
                .model_message =
                    "budget spent before " + std::string{request.context.tool_name},
            };
          },
          .on_tool_call = [&stop_dispatching](
                              const harnesscpp::ToolCall&) { stop_dispatching = true; },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> finished) {
                REQUIRE(finished);
                completion = std::move(*finished);
              },
      }));
  REQUIRE(pump_until(harness, [&completion] { return completion.has_value(); }));

  CHECK(second_calls == 0);
  REQUIRE(completion);
  CHECK(completion->tool_call_count == 2);
  CHECK(completion->rejected_tool_call_count == 1);
  CHECK(conversation.message_count() == 4);

  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 2);
  CHECK(recorded[1].body.find(R"({\"error\":\"budget spent before second_tool\"})") !=
        std::string::npos);
}

TEST_CASE("cancelling from the admission hook runs no handler and commits nothing") {
  // Only the tool round is scripted: a cancelled turn never asks for a final
  // response, so a second exchange would go unused.
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(two_tool_stream, "tool-request")});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::size_t handler_calls = 0;
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++handler_calls;
        return schemacpp::Json{.text = R"({"handled":"first"})"};
      }));
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("second_tool"),
                                      static_handler(R"({"handled":"second"})")));

  const auto messages_before = conversation.message_count();
  std::size_t admissions = 0;
  std::size_t observed_calls = 0;
  std::optional<harnesscpp::Error> outcome;
  REQUIRE(harness.send(
      conversation, "Run both tools",
      {
          .on_tool_request = [&](const harnesscpp::ToolRequest& request)
              -> std::optional<harnesscpp::ToolRejection> {
            ++admissions;
            // Admitting and cancelling at once: the host changed its mind
            // about the whole turn, not about this one call.
            harness.cancel(request.context.turn_id);
            return std::nullopt;
          },
          .on_tool_call =
              [&observed_calls](const harnesscpp::ToolCall&) { ++observed_calls; },
          .on_finished =
              [&outcome](harnesscpp::Result<harnesscpp::Completion> finished) {
                REQUIRE_FALSE(finished);
                outcome = finished.error();
              },
      }));
  REQUIRE(pump_until(harness, [&outcome] { return outcome.has_value(); }));

  CHECK(admissions == 1);
  CHECK(handler_calls == 0);
  CHECK(observed_calls == 0);
  REQUIRE(outcome);
  CHECK(outcome->category == harnesscpp::ErrorCategory::cancelled);
  CHECK(conversation.message_count() == messages_before);
  CHECK_FALSE(conversation.busy());
}

TEST_CASE("the soft round limit commits one round and keeps the history sendable") {
  auto config = test_config();
  config.max_tool_rounds = 1;
  config.tool_round_limit = harnesscpp::ToolRoundLimitPolicy::complete;

  const auto first_round = anthropic_tool_stream({
      {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":1})"},
  });
  // The round the limit refuses: tool calls and nothing else, so the turn commits
  // no assistant message and history ends with the first round's results.
  const auto excess_round = anthropic_tool_stream(
      {
          {.id = "call-b", .name = "second_tool", .arguments = R"({"ordinal":2})"},
      },
      "msg_excess");
  auto fixture = make_harness_fixture(
      std::move(config),
      {
          scripted_response(first_round, "tool-request"),
          scripted_response(excess_round, "stop-request"),
          scripted_response(anthropic_text_stream("second answer", "msg_second"),
                            "second-request"),
      });
  auto& server = fixture.server;
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;

  std::size_t first_calls = 0;
  std::size_t second_calls = 0;
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&first_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++first_calls;
        return schemacpp::Json{.text = R"({"handled":"first"})"};
      }));
  REQUIRE(harness.tools().add_dynamic(
      ordinal_tool_definition("second_tool"),
      [&second_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++second_calls;
        return schemacpp::Json{.text = R"({"handled":"second"})"};
      }));

  const auto completion = harness.send_and_wait(conversation, "Run the tool");
  REQUIRE(completion);
  CHECK(completion->finish_reason == harnesscpp::FinishReason::tool_round_limit);
  CHECK(completion->tool_round_count == 1);
  CHECK(completion->tool_call_count == 1);
  CHECK(completion->text.empty());
  REQUIRE(completion->unexecuted_tool_calls.size() == 1);
  CHECK(completion->unexecuted_tool_calls.front().id == "call-b");
  CHECK(completion->unexecuted_tool_calls.front().name == "second_tool");
  CHECK(completion->unexecuted_tool_calls.front().arguments.text == R"({"ordinal":2})");
  // The refused call never ran, so host state and committed history agree.
  CHECK(first_calls == 1);
  CHECK(second_calls == 0);
  REQUIRE(conversation.message_count() == 3);
  CHECK(conversation.messages().back().role == harnesscpp::Role::user);
  CHECK_FALSE(conversation.busy());

  const auto second = harness.send_and_wait(conversation, "Anything else?");
  REQUIRE(second);
  CHECK(second->text == "second answer");

  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 3);
  const auto& resumed_body = recorded[2].body;
  // The Messages API takes one message per role turn, so the tool results and the
  // new question travel as one user message rather than two in a row.
  CHECK(count_occurrences(resumed_body, R"("role":"user")") == 2);
  CHECK(count_occurrences(resumed_body, R"("role":"assistant")") == 1);
  require_order(resumed_body, R"("tool_use_id":"call-a")", "Anything else?");
  CHECK(resumed_body.find(R"("type":"tool_result"},{"text":"Anything else?")") !=
        std::string::npos);
}

TEST_CASE("large dropped calls reach the host intact") {
  auto config = test_config();
  config.max_tool_rounds = 1;
  config.tool_round_limit = harnesscpp::ToolRoundLimitPolicy::complete;

  const auto first_round = anthropic_tool_stream({
      {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":1})"},
  });
  // Two calls whose arguments together dwarf the worker's terminal event reserve.
  // They are reserved against the Conversation budget, not the event queue, so
  // they arrive whole rather than being shed to keep the completion deliverable.
  const std::string first_padding(600, 'p');
  const std::string second_padding(600, 'q');
  const std::string first_arguments =
      R"({"ordinal":2,"pad":")" + first_padding + R"("})";
  const std::string second_arguments =
      R"({"ordinal":3,"pad":")" + second_padding + R"("})";
  const auto excess_round = anthropic_tool_stream(
      {
          {.id = "call-b", .name = "second_tool", .arguments = first_arguments},
          {.id = "call-c", .name = "second_tool", .arguments = second_arguments},
      },
      "msg_excess");
  auto fixture = make_harness_fixture(
      std::move(config), {
                             scripted_response(first_round, "tool-request"),
                             scripted_response(excess_round, "stop-request"),
                         });
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("first_tool"),
                                      static_handler(R"({"handled":"first"})")));

  const auto completion = harness.send_and_wait(conversation, "Run the tool");

  REQUIRE(completion);
  CHECK(completion->finish_reason == harnesscpp::FinishReason::tool_round_limit);
  CHECK(completion->tool_round_count == 1);
  REQUIRE(completion->unexecuted_tool_calls.size() == 2);
  CHECK(completion->unexecuted_tool_calls[0].id == "call-b");
  CHECK(completion->unexecuted_tool_calls[0].arguments.text == first_arguments);
  CHECK(completion->unexecuted_tool_calls[1].id == "call-c");
  CHECK(completion->unexecuted_tool_calls[1].arguments.text == second_arguments);
  CHECK(conversation.message_count() == 3);
}

TEST_CASE("a Harness adopts a registry built before it and runs its handlers") {
  std::size_t calls = 0;
  harnesscpp::ToolRegistry tools;
  REQUIRE(tools.add_dynamic(
      ordinal_tool_definition("first_tool"),
      [&calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++calls;
        return schemacpp::Json{.text = R"({"handled":"first"})"};
      }));

  auto server = start_server();
  server.enqueue(scripted_response(anthropic_tool_stream({
      {.id = "call-a", .name = "first_tool", .arguments = R"({"ordinal":1})"},
  })));
  server.enqueue(scripted_response(final_stream));
  auto config = test_config();
  config.base_url = server.url();
  auto harness = unwrap(harnesscpp::Harness::create(config, std::move(tools)));

  CHECK(harness.tools().names() == std::vector<std::string>{"first_tool"});
  // Registration stays open through tools() after create().
  REQUIRE(harness.tools().add_dynamic(ordinal_tool_definition("second_tool"),
                                      static_handler(R"({"handled":"second"})")));
  CHECK(harness.tools().size() == 2);

  auto conversation = harnesscpp::Conversation::create();
  const auto completion = harness.send_and_wait(conversation, "Run the first tool");
  REQUIRE(completion);
  CHECK(completion->text == "all done");
  CHECK(calls == 1);
}

TEST_CASE("a user message that is not UTF-8 is refused before its turn is queued") {
  auto fixture = make_harness_fixture(test_config(), {});
  const auto turn = fixture.harness.send(fixture.conversation, "caf\xFF");
  REQUIRE_FALSE(turn);
  CHECK(turn.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(turn.error().message == "user message must be valid UTF-8");
  CHECK(fixture.server.requests().empty());
  CHECK(fixture.conversation.message_count() == 0);
}

TEST_CASE("a user message over the byte limit is refused for its size before its "
          "encoding is checked") {
  auto config = test_config();
  config.limits.max_conversation_bytes = 1024;
  auto fixture = make_harness_fixture(config, {});
  const auto turn =
      fixture.harness.send(fixture.conversation, std::string(4096, 'a') + "\xFF");
  REQUIRE_FALSE(turn);
  CHECK(turn.error().category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(fixture.server.requests().empty());
  CHECK(fixture.conversation.message_count() == 0);
}
