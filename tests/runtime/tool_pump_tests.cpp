#include "runtime_test_support.hpp"

#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

using namespace harnesscpp::test_support;

TEST_CASE("pump queues a tool result before notifying the ToolCall observer") {
  PumpFixture fixture;
  std::size_t queued_when_observed = 0;
  std::string observed_id;
  schemacpp::Json observed_result{};
  bool observed_is_error = true;
  const auto route = fixture.add(
      302,
      {
          .tools = one_tool("forecast",
                            [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                              return schemacpp::Json{.text = R"({"ok":true})"};
                            }),
          .callbacks =
              {
                  .on_tool_call =
                      [&](const harnesscpp::ToolCall& call) {
                        queued_when_observed = fixture.commands->size();
                        observed_id = call.id;
                        observed_result = call.result;
                        observed_is_error = call.is_error;
                      },
              },
      });
  CHECK(fixture.push_and_update(tool_event(route->id())).callbacks_delivered == 1);

  CHECK(queued_when_observed == 1);
  CHECK(observed_id == "call-1");
  CHECK(observed_result.text == R"({"ok":true})");
  CHECK_FALSE(observed_is_error);
  const auto result = pop_tool_result(fixture);
  REQUIRE(result);
  CHECK(result->result.text == R"({"ok":true})");
}

TEST_CASE("the observed ToolCall carries every field of the call it answers") {
  PumpFixture fixture;
  harnesscpp::TurnId handler_turn{};
  std::string handler_call_id;
  std::string handler_tool_name;
  std::uint32_t handler_round{};
  std::uint32_t handler_index{};
  std::string handler_arguments;
  std::string admitted_call_id;
  std::string admitted_arguments;
  std::optional<harnesscpp::ToolCall> observed;
  const auto route = fixture.add(
      312,
      {
          .tools = one_tool(
              "forecast",
              [&](const harnesscpp::ToolCallContext& context,
                  schemacpp::Json arguments) -> harnesscpp::Result<schemacpp::Json> {
                handler_turn = context.turn_id;
                handler_call_id = context.call_id;
                handler_tool_name = context.tool_name;
                handler_round = context.round;
                handler_index = context.index;
                handler_arguments = arguments.text;
                return schemacpp::Json{.text = R"({"ok":true})"};
              }),
          .callbacks = {
              .on_tool_request = [&](const harnesscpp::ToolRequest& request)
                  -> std::optional<harnesscpp::ToolRejection> {
                admitted_call_id = request.context.call_id;
                admitted_arguments = request.arguments.text;
                return std::nullopt;
              },
              .on_tool_call =
                  [&observed](const harnesscpp::ToolCall& call) { observed = call; },
          },
      });
  auto event = tool_event(route->id(), "forecast", "call-77");
  event.round = 3;
  event.index = 2;
  CHECK(fixture.push_and_update(std::move(event)).callbacks_delivered == 1);

  // The admission hook and the handler borrow the live call, so both still see
  // it whole; the observation owns what the event no longer needs.
  CHECK(admitted_call_id == "call-77");
  CHECK(admitted_arguments == R"({"z":2,"a":1})");
  CHECK(handler_turn == route->id());
  CHECK(handler_call_id == "call-77");
  CHECK(handler_tool_name == "forecast");
  CHECK(handler_round == 3);
  CHECK(handler_index == 2);
  CHECK(handler_arguments == R"({"z":2,"a":1})");
  REQUIRE(observed);
  CHECK(observed->turn_id == route->id());
  CHECK(observed->id == "call-77");
  CHECK(observed->name == "forecast");
  CHECK(observed->arguments.text == R"({"z":2,"a":1})");
  CHECK(observed->result.text == R"({"ok":true})");
  CHECK_FALSE(observed->is_error);
  CHECK(observed->round == 3);
  CHECK(observed->index == 2);
  const auto result = pop_tool_result(fixture);
  REQUIRE(result);
  CHECK(result->tool_call_id == "call-77");
  CHECK(result->result.text == R"({"ok":true})");
}

TEST_CASE("cancellation during a handler suppresses its result and later calls") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t first_calls = 0;
  std::size_t second_calls = 0;
  std::size_t observer_calls = 0;
  bool cancellation_requested = false;
  harnesscpp::detail::ToolSnapshot tools{
      registered_tool("first",
                      [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                        ++first_calls;
                        cancellation_requested = route->cancel();
                        return schemacpp::Json{.text = R"({"first":true})"};
                      }),
      registered_tool("second",
                      [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                        ++second_calls;
                        return schemacpp::Json{.text = R"({"second":true})"};
                      }),
  };
  route =
      fixture.add(303, {
                           .tools = frozen_tools(std::move(tools)),
                           .callbacks =
                               {
                                   .on_tool_call =
                                       [&observer_calls](const harnesscpp::ToolCall&) {
                                         ++observer_calls;
                                       },
                               },
                       });
  REQUIRE(fixture.push(tool_event(route->id(), "first", "call-1")));
  const auto stats =
      fixture.push_and_update(tool_event(route->id(), "second", "call-2"));

  CHECK(stats.events_remaining == 0);
  CHECK(cancellation_requested);
  CHECK(first_calls == 1);
  CHECK(second_calls == 0);
  CHECK(observer_calls == 0);
  CHECK(fixture.commands->size() == 1);
  auto command = fixture.commands->try_pop();
  REQUIRE(command);
  CHECK(std::holds_alternative<harnesscpp::detail::CancelTurnCommand>(*command));
}

TEST_CASE("fatal tool result failure suppresses every later handler") {
  PumpFixture fixture;
  std::size_t first_calls = 0;
  std::size_t second_calls = 0;
  const harnesscpp::detail::ToolSnapshot tools{
      registered_tool(
          "first",
          [&first_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
            ++first_calls;
            return schemacpp::Json{.text = R"({"oversized":true})"};
          }),
      registered_tool(
          "second",
          [&second_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
            ++second_calls;
            return schemacpp::Json{.text = "{}"};
          }),
  };
  const auto route =
      fixture.add(306, {.tools = frozen_tools(tools), .max_tool_result_bytes = 2});
  REQUIRE(fixture.push(tool_event(route->id(), "first", "call-1")));
  const auto stats =
      fixture.push_and_update(tool_event(route->id(), "second", "call-2"));

  CHECK(stats.events_remaining == 0);
  CHECK(first_calls == 1);
  CHECK(second_calls == 0);
  CHECK(fixture.commands->size() == 1);
  const auto result = pop_tool_result(fixture);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == harnesscpp::ErrorCategory::resource_limit);
}

TEST_CASE("cumulative result failure suppresses remaining calls in the batch") {
  PumpFixture fixture;
  std::array<std::size_t, 3> calls{};
  const auto handler = [&calls](const std::size_t index) {
    return [&calls, index](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
      ++calls[index];
      return schemacpp::Json{.text = "{}"};
    };
  };
  const harnesscpp::detail::ToolSnapshot tools{
      registered_tool("first", handler(0)),
      registered_tool("second", handler(1)),
      registered_tool("third", handler(2)),
  };
  const auto route = fixture.add(307, {.tools = frozen_tools(tools)});
  constexpr std::size_t two_results_minus_one = 17;
  REQUIRE(
      fixture.push(tool_event(route->id(), "first", "call-1", two_results_minus_one)));
  REQUIRE(
      fixture.push(tool_event(route->id(), "second", "call-2", two_results_minus_one)));
  const auto stats = fixture.push_and_update(
      tool_event(route->id(), "third", "call-3", two_results_minus_one));

  CHECK(stats.events_remaining == 0);
  CHECK(calls == std::array<std::size_t, 3>{1, 1, 0});
  CHECK(fixture.commands->size() == 2);
  CHECK(pop_tool_result(fixture).has_value());
  CHECK_FALSE(pop_tool_result(fixture).has_value());
}

TEST_CASE("detached routes continue dispatching tool calls") {
  PumpFixture fixture;
  std::size_t handler_calls = 0;
  const auto route = fixture.add(
      304,
      {.tools = one_tool(
           "forecast",
           [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
             ++handler_calls;
             return schemacpp::Json{.text = R"({"ok":true})"};
           })});
  route->detach();

  CHECK(fixture.push_and_update(tool_event(route->id())).callbacks_delivered == 1);

  CHECK(handler_calls == 1);
  CHECK(pop_tool_result(fixture));
}

TEST_CASE("a terminal route suppresses a previously buffered tool call") {
  PumpFixture fixture;
  std::size_t handler_calls = 0;
  std::size_t observer_calls = 0;
  bool completed = false;
  const auto route = fixture.add(
      305,
      {
          .tools = one_tool(
              "forecast",
              [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                ++handler_calls;
                return schemacpp::Json{.text = R"({"ok":true})"};
              }),
          .callbacks = {
              .on_tool_call =
                  [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
              .on_finished =
                  [&completed](harnesscpp::Result<harnesscpp::Completion> done) {
                    completed = done.has_value();
                  },
          },
      });
  CHECK(fixture.push_and_update(tool_event(route->id()), 1024, {.max_callbacks = 0})
            .events_remaining == 1);

  const auto terminal = fixture.push_and_update(completion_event(route->id()));

  CHECK(terminal.callbacks_delivered == 1);
  CHECK(terminal.events_remaining == 0);
  CHECK(completed);
  CHECK(route->terminal());
  CHECK(handler_calls == 0);
  CHECK(observer_calls == 0);
  CHECK(fixture.commands->size() == 0);
  CHECK(fixture.pump.live_route_count() == 0);
}

TEST_CASE("an admission hook refuses one call and lets the next through") {
  PumpFixture fixture;
  std::size_t handler_calls = 0;
  std::size_t admissions = 0;
  std::string second_request_call_id;
  std::string second_request_tool_name;
  std::string second_request_arguments;
  std::vector<bool> observed_errors;
  std::vector<std::string> observed_results;
  const auto route = fixture.add(
      310,
      {
          .tools =
              one_tool("forecast",
                       [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                         ++handler_calls;
                         return schemacpp::Json{.text = R"({"ok":true})"};
                       }),
          .callbacks = {
              .on_tool_request = [&](const harnesscpp::ToolRequest& request)
                  -> std::optional<harnesscpp::ToolRejection> {
                if (++admissions == 1) {
                  return std::nullopt;
                }
                second_request_call_id = std::string{request.context.call_id};
                second_request_tool_name = std::string{request.context.tool_name};
                second_request_arguments = request.arguments.text;
                return harnesscpp::ToolRejection{.model_message = "one call is enough"};
              },
              .on_tool_call =
                  [&](const harnesscpp::ToolCall& call) {
                    observed_errors.push_back(call.is_error);
                    observed_results.push_back(call.result.text);
                  },
          },
      });
  REQUIRE(fixture.push(tool_event(route->id(), "forecast", "call-1")));
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-2"))
            .events_remaining == 0);

  CHECK(admissions == 2);
  CHECK(handler_calls == 1);
  CHECK(second_request_call_id == "call-2");
  CHECK(second_request_tool_name == "forecast");
  CHECK(second_request_arguments == R"({"z":2,"a":1})");
  CHECK(observed_errors == std::vector<bool>{false, true});
  REQUIRE(observed_results.size() == 2);
  CHECK(observed_results[0] == R"({"ok":true})");
  CHECK(observed_results[1] == R"({"error":"one call is enough"})");
  // The refusal is a result like any other: the worker gets both, so the model
  // sees an answer for every call it made.
  CHECK(fixture.commands->size() == 2);
  for (const auto expected_error : {false, true}) {
    const auto posted = pop_tool_result(fixture);
    REQUIRE(posted);
    CHECK(posted->is_error == expected_error);
  }
}

TEST_CASE("the per-turn call limit refuses calls past it without failing the turn") {
  PumpFixture fixture;
  std::size_t handler_calls = 0;
  std::size_t admissions = 0;
  std::vector<std::string> observed_results;
  const auto route = fixture.add(
      311,
      {
          .tools = one_tool(
              "forecast",
              [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                ++handler_calls;
                return schemacpp::Json{.text = R"({"ok":true})"};
              }),
          .max_tool_calls = 1,
          .callbacks = {
              .on_tool_request = [&admissions](const harnesscpp::ToolRequest&)
                  -> std::optional<harnesscpp::ToolRejection> {
                ++admissions;
                return std::nullopt;
              },
              .on_tool_call =
                  [&observed_results](const harnesscpp::ToolCall& call) {
                    observed_results.push_back(call.result.text);
                  },
          },
      });
  REQUIRE(fixture.push(tool_event(route->id(), "forecast", "call-1")));
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-2"))
            .events_remaining == 0);

  CHECK(handler_calls == 1);
  // The limit is checked before the hook, so the refused call never reaches it.
  CHECK(admissions == 1);
  REQUIRE(observed_results.size() == 2);
  CHECK(observed_results[0] == R"({"ok":true})");
  CHECK(
      observed_results[1] ==
      R"({"error":"tool call limit for this turn reached; respond without calling tools"})");
  CHECK(fixture.commands->size() == 2);
}

TEST_CASE("an unknown tool spends the call limit without consulting the hook") {
  PumpFixture fixture;
  std::size_t admissions = 0;
  std::vector<bool> observed_errors;
  std::vector<std::string> observed_results;
  const auto route = fixture.add(
      312,
      {
          .tools = one_tool("forecast",
                            [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                              return schemacpp::Json{.text = R"({"ok":true})"};
                            }),
          .max_tool_calls = 1,
          .callbacks = {
              .on_tool_request = [&admissions](const harnesscpp::ToolRequest&)
                  -> std::optional<harnesscpp::ToolRejection> {
                ++admissions;
                return std::nullopt;
              },
              .on_tool_call =
                  [&](const harnesscpp::ToolCall& call) {
                    observed_errors.push_back(call.is_error);
                    observed_results.push_back(call.result.text);
                  },
          },
      });
  REQUIRE(fixture.push(tool_event(route->id(), "absent_tool", "call-1")));
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-2"))
            .events_remaining == 0);

  CHECK(admissions == 0);
  CHECK(observed_errors == std::vector<bool>{true, true});
  REQUIRE(observed_results.size() == 2);
  CHECK(observed_results[0] ==
        R"({"error":"unknown tool \"absent_tool\"; known tools: forecast"})");
  CHECK(
      observed_results[1] ==
      R"({"error":"tool call limit for this turn reached; respond without calling tools"})");
  for (std::size_t posted = 0; posted < 2; ++posted) {
    const auto result = pop_tool_result(fixture);
    REQUIRE(result);
    CHECK(result->is_error);
  }
}

TEST_CASE("a throwing admission hook refuses the call and the turn continues") {
  PumpFixture fixture;
  std::size_t handler_calls = 0;
  std::vector<std::string> observed_results;
  const auto route = fixture.add(
      313,
      {
          .tools = one_tool(
              "forecast",
              [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                ++handler_calls;
                return schemacpp::Json{.text = R"({"ok":true})"};
              }),
          .callbacks = {
              .on_tool_request = [](const harnesscpp::ToolRequest&)
                  -> std::optional<harnesscpp::ToolRejection> {
                throw std::runtime_error{"policy exploded"};
              },
              .on_tool_call =
                  [&observed_results](const harnesscpp::ToolCall& call) {
                    observed_results.push_back(call.result.text);
                  },
          },
      });
  REQUIRE(fixture.push(tool_event(route->id(), "forecast", "call-1")));
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-2"))
            .events_remaining == 0);

  CHECK(handler_calls == 0);
  // The documented contract: the model is told exactly what a throwing handler
  // tells it, so it cannot tell the hook from the handler.
  CHECK(observed_results ==
        std::vector<std::string>{R"({"error":"tool handler returned an error"})",
                                 R"({"error":"tool handler returned an error"})"});
  CHECK(fixture.commands->size() == 2);
}

TEST_CASE("an admission hook that disconnects suppresses its own observation") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t observer_calls = 0;
  bool disconnected = false;
  route = fixture.add(
      314,
      {
          .tools = one_tool("forecast",
                            [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                              return schemacpp::Json{.text = R"({"ok":true})"};
                            }),
          .callbacks = {
              .on_tool_request = [&](const harnesscpp::ToolRequest&)
                  -> std::optional<harnesscpp::ToolRejection> {
                disconnected = route->disconnect();
                return harnesscpp::ToolRejection{.model_message = "no more tools"};
              },
              .on_tool_call =
                  [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
          },
      });
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-1"))
            .events_remaining == 0);

  CHECK(disconnected);
  CHECK(observer_calls == 0);
  // Dropping the callbacks stops delivery, not the loop: the refusal still
  // reaches the worker so the model gets an answer for the call it made.
  CHECK(fixture.commands->size() == 1);
  const auto posted = pop_tool_result(fixture);
  REQUIRE(posted);
  CHECK(posted->is_error);
  CHECK(posted->result.text == R"({"error":"no more tools"})");
}

TEST_CASE("an admission hook that cancels stops the call it admitted") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t handler_calls = 0;
  std::size_t observer_calls = 0;
  bool cancellation_requested = false;
  route = fixture.add(
      315,
      {
          .tools = one_tool(
              "forecast",
              [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                ++handler_calls;
                return schemacpp::Json{.text = R"({"ok":true})"};
              }),
          .callbacks = {
              .on_tool_request = [&](const harnesscpp::ToolRequest&)
                  -> std::optional<harnesscpp::ToolRejection> {
                cancellation_requested = route->cancel();
                return std::nullopt;
              },
              .on_tool_call =
                  [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
          },
      });
  CHECK(fixture.push_and_update(tool_event(route->id(), "forecast", "call-1"))
            .events_remaining == 0);

  CHECK(cancellation_requested);
  // Admitting a call the host then cancelled is not permission to run it: the
  // handler's side effects would outlive the transcript the rollback discards.
  CHECK(handler_calls == 0);
  CHECK(observer_calls == 0);
  // Only the cancellation reaches the worker; no result is posted for the call.
  CHECK(fixture.commands->size() == 1);
  auto command = fixture.commands->try_pop();
  REQUIRE(command);
  CHECK(std::holds_alternative<harnesscpp::detail::CancelTurnCommand>(*command));
}

TEST_CASE("deferred tool resolves inline in one pump unit like an ordinary tool") {
  PumpFixture fixture;
  harnesscpp::ToolRegistry registry;
  REQUIRE(registry.add_deferred_dynamic(
      tool_definition("inline_tool"),
      [](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
        CHECK(reply.complete(schemacpp::Json{.text = R"({"inline":true})"}));
        CHECK_FALSE(reply.complete(schemacpp::Json{.text = R"({"again":true})"}));
      }));
  std::optional<harnesscpp::ToolCall> observed;
  const auto route = fixture.add(
      320,
      {
          .tools = harnesscpp::detail::ToolRegistryAccess::snapshot(registry).entries,
          .callbacks = {.on_tool_call =
                            [&](const harnesscpp::ToolCall& call) { observed = call; }},
      });

  const auto stats = fixture.push_and_update(tool_event(route->id(), "inline_tool"));
  CHECK(stats.callbacks_delivered == 1);
  CHECK(stats.events_remaining == 0);
  REQUIRE(observed);
  CHECK_FALSE(observed->is_error);
  CHECK(observed->result.text == R"({"inline":true})");
  const auto posted = pop_tool_result(fixture);
  REQUIRE(posted);
  CHECK(posted->result.text == R"({"inline":true})");
}

TEST_CASE("deferred tool holds until resolved and honors max_callbacks on settlement") {
  PumpFixture fixture;
  harnesscpp::ToolRegistry registry;
  std::optional<harnesscpp::ToolReply<schemacpp::Json>> held;
  REQUIRE(registry.add_deferred_dynamic(
      tool_definition("slow"),
      [&held](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
        held.emplace(std::move(reply));
      }));
  std::optional<harnesscpp::ToolCall> observed;
  const auto route = fixture.add(
      321,
      {
          .tools = harnesscpp::detail::ToolRegistryAccess::snapshot(registry).entries,
          .callbacks = {.on_tool_call =
                            [&](const harnesscpp::ToolCall& call) { observed = call; }},
      });

  CHECK(fixture.push_and_update(tool_event(route->id(), "slow")).callbacks_delivered ==
        1);
  REQUIRE(held);
  CHECK_FALSE(held->cancelled());
  CHECK_FALSE(observed.has_value());
  CHECK(fixture.commands->size() == 0);

  REQUIRE(held->complete(schemacpp::Json{.text = R"({"done":1})"}));
  // max_callbacks = 0 ingests the resolution without running on_tool_call or posting.
  const auto paused = fixture.update({.max_callbacks = 0});
  CHECK(paused.callbacks_delivered == 0);
  CHECK(paused.events_remaining == 1);
  CHECK(paused.budget_exhausted);
  CHECK_FALSE(observed.has_value());
  CHECK(fixture.commands->size() == 0);

  const auto settled = fixture.update();
  CHECK(settled.callbacks_delivered == 1);
  CHECK(settled.events_remaining == 0);
  REQUIRE(observed);
  CHECK(observed->result.text == R"({"done":1})");
  const auto posted = pop_tool_result(fixture);
  REQUIRE(posted);
  CHECK(posted->result.text == R"({"done":1})");
}

TEST_CASE("deferred stop_token fires on cancel and shutdown") {
  SECTION("cancel") {
    PumpFixture fixture;
    harnesscpp::ToolRegistry registry;
    std::optional<harnesscpp::ToolReply<schemacpp::Json>> held;
    REQUIRE(registry.add_deferred_dynamic(
        tool_definition("slow"),
        [&held](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          held.emplace(std::move(reply));
        }));
    const auto route = fixture.add(
        322,
        {.tools = harnesscpp::detail::ToolRegistryAccess::snapshot(registry).entries});
    CHECK(
        fixture.push_and_update(tool_event(route->id(), "slow")).callbacks_delivered ==
        1);
    REQUIRE(held);

    bool stop_fired = false;
    bool late_fail_inside_callback = true;
    const std::stop_callback on_stop{held->stop_token(), [&] {
                                       stop_fired = true;
                                       late_fail_inside_callback = held->fail("late");
                                     }};
    CHECK(route->cancel());
    CHECK(stop_fired);
    CHECK_FALSE(late_fail_inside_callback);
    CHECK(held->cancelled());
    CHECK_FALSE(held->complete(schemacpp::Json{.text = "{}"}));
    // Only the cancel command was posted; no tool result.
    CHECK(fixture.commands->size() == 1);
  }

  SECTION("shutdown") {
    PumpFixture fixture;
    harnesscpp::ToolRegistry registry;
    std::optional<harnesscpp::ToolReply<schemacpp::Json>> held;
    std::size_t buffered_runs = 0;
    REQUIRE(registry.add_deferred_dynamic(
        tool_definition("slow"),
        [&held](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          held.emplace(std::move(reply));
        }));
    REQUIRE(registry.add_dynamic(
        tool_definition("buffered"),
        [&buffered_runs](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
          ++buffered_runs;
          return schemacpp::Json{.text = "{}"};
        }));
    const auto route = fixture.add(
        323,
        {.tools = harnesscpp::detail::ToolRegistryAccess::snapshot(registry).entries});
    REQUIRE(fixture.push(tool_event(route->id(), "slow", "call-1")));
    REQUIRE(fixture.push(tool_event(route->id(), "buffered", "call-2")));
    CHECK(fixture.update({.max_callbacks = 1}).callbacks_delivered == 1);
    REQUIRE(held);

    bool stop_fired = false;
    bool saw_finished = false;
    bool saw_busy = true;
    const std::stop_callback on_stop{held->stop_token(), [&] {
                                       stop_fired = true;
                                       saw_finished = route->finished();
                                       saw_busy = fixture.conversation->busy;
                                       CHECK(fixture.update().callbacks_delivered == 0);
                                     }};
    fixture.pump.shutdown();
    CHECK(stop_fired);
    CHECK(saw_finished);
    CHECK_FALSE(saw_busy);
    CHECK(buffered_runs == 0);
    CHECK(held->cancelled());
    CHECK_FALSE(held->complete(schemacpp::Json{.text = "{}"}));
  }
}
