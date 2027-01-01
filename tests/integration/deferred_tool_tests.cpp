#include "support/harness_test_support.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace harnesscpp::test_support;

namespace {

struct TravelArgs {
  std::string destination{};
  std::int32_t steps{1};
};

struct TravelResult {
  bool arrived{};
  std::string place{};
};

struct StrictArgs {
  std::string key{};
  std::int32_t count{};
};

struct Position {
  std::int32_t x{};
  std::int32_t y{};
};

struct RouteArgs {
  Position from{};
  Position to{};
};

struct[[= schemacpp::transparent]] ValidPort {
  [[= schemacpp::range{.min = 1, .max = 65535}]] std::uint16_t value{};
};

[[nodiscard]] schemacpp::Status check_odd_step(const std::int32_t& value) {
  if (value % 2 != 0) {
    return {};
  }
  return schemacpp::fail("must be odd", "even step rejected on host");
}

struct CheckedArgs {
  [[
    = schemacpp::range{.min = 1, .max = 10}, = schemacpp::check<&check_odd_step>
  ]] std::int32_t step{};
};

struct BadDefaultArgs {
  [[= schemacpp::range{.min = 1}]] std::int32_t count{0};
};

struct ThrowingResult {
  std::int32_t mode{};

  [[= schemacpp::validator]] schemacpp::Status check_mode() const {
    if (mode == 1) {
      throw std::runtime_error{"secret validator boom"};
    }
    if (mode == 2) {
      throw 99;
    }
    return {};
  }
};

struct Answer {
  std::string summary{};
};

void require_order(const std::string& text, const std::string_view first,
                   const std::string_view second) {
  const auto first_pos = text.find(first);
  const auto second_pos = text.find(second);
  REQUIRE(first_pos != std::string::npos);
  REQUIRE(second_pos != std::string::npos);
  CHECK(first_pos < second_pos);
}

[[nodiscard]] harnesscpp::ToolDefinition
raw_tool_definition(std::string name, const bool strict = false) {
  return {
      .name = std::move(name),
      .description = "Dynamic deferred tool",
      .input_schema =
          {.text =
               R"({"type":"object","properties":{"value":{"type":"integer"}},"required":["value"],"additionalProperties":false})"},
      .strict = strict,
  };
}

} // namespace

TEST_CASE(
    "deferred tool resolves from another thread and wakes send_and_wait and ask") {
  SECTION("send_and_wait with reflected add_deferred and context") {
    auto fixture = make_harness_fixture(
        test_config(),
        {scripted_response(anthropic_tool_stream(
             {{.id = "call-1",
               .name = "travel",
               .arguments = R"({"destination":"harbor","steps":4})"}})),
         scripted_response(anthropic_text_stream("Reached the harbor."))});

    std::string seen_call_id;
    std::string seen_tool_name;
    std::uint32_t seen_round{};
    std::uint32_t seen_index{};
    std::jthread worker;
    bool worker_cancelled_before = true;
    bool worker_first_ok = false;
    bool worker_second_ok = true;
    bool worker_fail_ok = true;

    REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
        {.name = "travel", .description = "Walk somewhere"},
        [&](const harnesscpp::ToolCallContext& context, TravelArgs args,
            harnesscpp::ToolReply<TravelResult> reply) {
          seen_call_id = std::string{context.call_id};
          seen_tool_name = std::string{context.tool_name};
          seen_round = context.round;
          seen_index = context.index;
          worker = std::jthread{
              [&, args = std::move(args), reply = std::move(reply)]() mutable {
                worker_cancelled_before = reply.cancelled();
                worker_first_ok = reply.complete(TravelResult{
                    .arrived = true,
                    .place = args.destination + ":" + std::to_string(args.steps),
                });
                // At-most-once: subsequent calls return false.
                worker_second_ok =
                    reply.complete(TravelResult{.arrived = false, .place = "again"});
                worker_fail_ok = reply.fail("too late");
              }};
        }));

    const auto completion =
        fixture.harness.send_and_wait(fixture.conversation, "Walk to the harbor");
    if (worker.joinable()) {
      worker.join();
    }
    CHECK_FALSE(worker_cancelled_before);
    CHECK(worker_first_ok);
    CHECK_FALSE(worker_second_ok);
    CHECK_FALSE(worker_fail_ok);
    REQUIRE(completion);
    CHECK(completion->text == "Reached the harbor.");
    CHECK(completion->tool_round_count == 1);
    CHECK(completion->tool_call_count == 1);
    CHECK(seen_call_id == "call-1");
    CHECK(seen_tool_name == "travel");
    CHECK(seen_round == 1);
    CHECK(seen_index == 0);

    const auto requests = fixture.server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[1].body.contains(R"(harbor:4)"));
    CHECK(fixture.conversation.message_count() == 4);
  }

  SECTION("ask<T> wakes for off-thread dynamic deferred tool") {
    auto fixture = make_harness_fixture(
        test_config(),
        {scripted_response(anthropic_tool_stream(
             {{.id = "call-1", .name = "lookup", .arguments = R"({"value":7})"}})),
         scripted_response(anthropic_text_stream(R"({"summary":"value is 7"})"))});

    std::jthread worker;
    bool worker_completed = false;
    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("lookup"),
        [&](schemacpp::Json args, harnesscpp::ToolReply<schemacpp::Json> reply) {
          worker = std::jthread{
              [&, args = std::move(args), reply = std::move(reply)]() mutable {
                worker_completed = reply.complete(std::move(args));
              }};
        }));

    const auto answered =
        fixture.harness.ask<Answer>(fixture.conversation, "Look up value 7");
    if (worker.joinable()) {
      worker.join();
    }
    CHECK(worker_completed);
    REQUIRE(answered);
    CHECK(answered->value.summary == "value is 7");
    CHECK(answered->completion.tool_call_count == 1);
  }

  SECTION("void ToolReply resolves with empty JSON object") {
    auto fixture = make_harness_fixture(
        test_config(), {scripted_response(anthropic_tool_stream(
                            {{.id = "call-1",
                              .name = "ping",
                              .arguments = R"({"destination":"dock"})"}})),
                        scripted_response(anthropic_text_stream("Pinged."))});

    std::jthread worker;
    bool first_ok = false;
    bool second_ok = true;
    REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
        {.name = "ping", .description = "Ping a destination"},
        [&](TravelArgs, harnesscpp::ToolReply<void> reply) {
          worker = std::jthread{[&, reply = std::move(reply)]() mutable {
            first_ok = reply.complete();
            second_ok = reply.complete();
          }};
        }));

    const auto completion =
        fixture.harness.send_and_wait(fixture.conversation, "Ping the dock");
    if (worker.joinable()) {
      worker.join();
    }
    CHECK(first_ok);
    CHECK_FALSE(second_ok);
    REQUIRE(completion);
    CHECK(completion->text == "Pinged.");
    const auto requests = fixture.server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[1].body.contains(R"("content":"{}")"));
  }
}

TEST_CASE(
    "deferred tool resolved inside its own handler behaves like an ordinary tool") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(anthropic_tool_stream(
                          {{.id = "call-1",
                            .name = "travel",
                            .arguments = R"({"destination":"bridge"})"}})),
                      scripted_response(anthropic_text_stream("At the bridge."))});

  std::vector<std::string> timeline;
  std::optional<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Completion> completion;
  const auto host_thread = std::this_thread::get_id();
  std::thread::id observer_thread{};

  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "travel", .description = "Walk somewhere"},
      [&](TravelArgs args, harnesscpp::ToolReply<TravelResult> reply) {
        timeline.emplace_back("handler");
        CHECK(reply.complete(
            TravelResult{.arrived = true, .place = std::move(args.destination)}));
      }));

  auto turn = unwrap(fixture.harness.send(
      fixture.conversation, "Walk to the bridge",
      {
          .on_tool_call =
              [&](const harnesscpp::ToolCall& call) {
                timeline.emplace_back("observer");
                observer_thread = std::this_thread::get_id();
                observed = call;
              },
          .on_finished =
              [&](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  // One delivery unit runs both the handler and its on_tool_call observer.
  REQUIRE(pump_one_until(fixture.harness, [&] { return timeline.size() >= 2; }));
  CHECK(timeline == std::vector<std::string>{"handler", "observer"});
  CHECK(observer_thread == host_thread);
  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));

  REQUIRE(observed);
  CHECK_FALSE(observed->is_error);
  CHECK(observed->result.text == R"({"arrived":true,"place":"bridge"})");
  CHECK(completion->text == "At the bridge.");
}

TEST_CASE(
    "out-of-order deferred completions preserve call-ID order on resend and commit") {
  const auto three_calls = anthropic_tool_stream({
      {.id = "call-a", .name = "slow_a", .arguments = R"({"destination":"alpha"})"},
      {.id = "call-b", .name = "sync_b", .arguments = R"({"destination":"beta"})"},
      {.id = "call-c", .name = "slow_c", .arguments = R"({"destination":"gamma"})"},
  });
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(three_calls, "round-1"),
                      scripted_response(anthropic_text_stream("all three"), "final")});

  std::optional<harnesscpp::ToolReply<TravelResult>> reply_a;
  std::optional<harnesscpp::ToolReply<TravelResult>> reply_c;
  std::vector<std::string> observed_order;
  std::vector<std::thread::id> observer_threads;
  std::optional<harnesscpp::Completion> completion;

  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "slow_a", .description = "First deferred tool"},
      [&](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        reply_a.emplace(std::move(reply));
      }));
  REQUIRE(fixture.harness.tools().add<TravelArgs>(
      {.name = "sync_b", .description = "Ordinary middle tool"}, [](TravelArgs args) {
        return TravelResult{.arrived = true, .place = std::move(args.destination)};
      }));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "slow_c", .description = "Third deferred tool"},
      [&](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        reply_c.emplace(std::move(reply));
      }));

  REQUIRE(fixture.harness.send(
      fixture.conversation, "Run all three",
      {
          .on_tool_call =
              [&](const harnesscpp::ToolCall& call) {
                observed_order.push_back(call.id);
                observer_threads.push_back(std::this_thread::get_id());
              },
          .on_finished =
              [&](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  // Wait until all three calls have been dispatched (sync_b completes inline).
  REQUIRE(pump_until(fixture.harness,
                     [&] { return reply_a.has_value() && reply_c.has_value(); }));
  CHECK(observed_order == std::vector<std::string>{"call-b"});
  CHECK_FALSE(completion.has_value());

  // Resolve call-c BEFORE call-a from separate threads.
  bool completed_c = false;
  {
    std::jthread finish_c{[&completed_c, reply = std::move(*reply_c)]() mutable {
      completed_c = reply.complete(TravelResult{.arrived = true, .place = "gamma"});
    }};
  }
  CHECK(completed_c);
  REQUIRE(pump_until(fixture.harness, [&] { return observed_order.size() == 2; }));
  CHECK(observed_order == std::vector<std::string>{"call-b", "call-c"});
  CHECK(fixture.server.requests().size() == 1);

  bool completed_a = false;
  {
    std::jthread finish_a{[&completed_a, reply = std::move(*reply_a)]() mutable {
      completed_a = reply.complete(TravelResult{.arrived = true, .place = "alpha"});
    }};
  }
  CHECK(completed_a);
  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));

  // Observations fired in completion order on the host thread...
  CHECK(observed_order == std::vector<std::string>{"call-b", "call-c", "call-a"});
  for (const auto tid : observer_threads) {
    CHECK(tid == std::this_thread::get_id());
  }

  // ...while the provider resend and committed history preserve provider call-ID order.
  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  require_order(requests[1].body, R"("tool_use_id":"call-a")",
                R"("tool_use_id":"call-b")");
  require_order(requests[1].body, R"("tool_use_id":"call-b")",
                R"("tool_use_id":"call-c")");

  REQUIRE(fixture.conversation.message_count() == 4);
  const auto& result_blocks = fixture.conversation.messages()[2].content;
  REQUIRE(result_blocks.size() == 3);
  CHECK(std::get<harnesscpp::ToolResultBlock>(result_blocks[0]).tool_call_id ==
        "call-a");
  CHECK(std::get<harnesscpp::ToolResultBlock>(result_blocks[1]).tool_call_id ==
        "call-b");
  CHECK(std::get<harnesscpp::ToolResultBlock>(result_blocks[2]).tool_call_id ==
        "call-c");
}

TEST_CASE("dropped ToolReply sends a tool error without hanging the turn") {
  const auto calls = anthropic_tool_stream({
      {.id = "call-inline-drop",
       .name = "drop_inline",
       .arguments = R"({"destination":"a"})"},
      {.id = "call-later-drop",
       .name = "drop_later",
       .arguments = R"({"destination":"b"})"},
      {.id = "call-overwrite-drop",
       .name = "drop_overwrite",
       .arguments = R"({"destination":"c"})"},
  });
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(calls),
                      scripted_response(anthropic_text_stream("recovered"))});

  std::optional<harnesscpp::ToolReply<TravelResult>> later_reply;
  std::optional<harnesscpp::ToolReply<TravelResult>> overwrite_reply;
  std::vector<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Completion> completion;

  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "drop_inline", .description = "Drops reply immediately"},
      [](TravelArgs, harnesscpp::ToolReply<TravelResult>) {}));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "drop_later", .description = "Drops reply on another thread"},
      [&later_reply](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        later_reply.emplace(std::move(reply));
      }));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "drop_overwrite", .description = "Drops reply via move assignment"},
      [&overwrite_reply](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        overwrite_reply.emplace(std::move(reply));
      }));

  REQUIRE(fixture.harness.send(
      fixture.conversation, "Drop all three",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(call);
              },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  REQUIRE(pump_until(fixture.harness, [&] {
    return later_reply.has_value() && overwrite_reply.has_value();
  }));
  // Drop on another thread.
  {
    std::jthread dropper{[reply = std::move(*later_reply)]() mutable {
      // Destroyed at end of scope without resolving.
      (void)reply;
    }};
  }
  // Drop via move-assigning an inert reply over the live one.
  *overwrite_reply = harnesscpp::ToolReply<TravelResult>{};

  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
  CHECK(completion->text == "recovered");
  REQUIRE(observed.size() == 3);
  for (const auto& call : observed) {
    CHECK(call.is_error);
    CHECK(call.result.text == R"({"error":"tool handler returned an error"})");
    REQUIRE(call.error);
    CHECK(call.error->category == harnesscpp::ErrorCategory::tool);
    CHECK(call.error->tool_stage == schemacpp::ErrorStage::handler);
    CHECK(call.error->message == "deferred tool reply was dropped without resolving");
  }
}

TEST_CASE("deferred handler exceptions are distinguished from dropped replies") {
  const auto calls = anthropic_tool_stream({
      {.id = "call-std", .name = "throw_std", .arguments = R"({"destination":"a"})"},
      {.id = "call-nonstd",
       .name = "throw_nonstd",
       .arguments = R"({"destination":"b"})"},
      {.id = "call-stash-throw",
       .name = "stash_then_throw",
       .arguments = R"({"destination":"c"})"},
      {.id = "call-resolve-throw",
       .name = "resolve_then_throw",
       .arguments = R"({"destination":"d"})"},
  });
  auto fixture = make_harness_fixture(
      test_config(),
      {scripted_response(calls), scripted_response(anthropic_text_stream("handled"))});

  std::optional<harnesscpp::ToolReply<TravelResult>> stashed_reply;
  std::vector<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Completion> completion;

  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "throw_std", .description = "Throws std::runtime_error before resolve"},
      [](TravelArgs, harnesscpp::ToolReply<TravelResult>) {
        throw std::runtime_error{"secret crash detail"};
      }));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "throw_nonstd", .description = "Throws non-std exception"},
      [](TravelArgs, harnesscpp::ToolReply<TravelResult>) { throw 42; }));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "stash_then_throw", .description = "Stashes reply then throws"},
      [&stashed_reply](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        stashed_reply.emplace(std::move(reply));
        throw std::runtime_error{"failed after stash"};
      }));
  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "resolve_then_throw", .description = "Resolves inline then throws"},
      [](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        CHECK(reply.complete(TravelResult{.arrived = true, .place = "kept"}));
        throw std::runtime_error{"post-resolve cleanup failed"};
      }));

  REQUIRE(fixture.harness.send(
      fixture.conversation, "Trigger exceptions",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(call);
              },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
  CHECK(completion->text == "handled");
  REQUIRE(observed.size() == 4);

  // 1. std::exception before resolving -> ErrorStage::exception, fixed model text.
  CHECK(observed[0].id == "call-std");
  CHECK(observed[0].is_error);
  CHECK(observed[0].result.text == R"({"error":"tool handler returned an error"})");
  REQUIRE(observed[0].error);
  CHECK(observed[0].error->category == harnesscpp::ErrorCategory::tool);
  CHECK(observed[0].error->tool_stage == schemacpp::ErrorStage::exception);
  CHECK(observed[0].error->message == "uncaught exception: secret crash detail");
  CHECK(observed[0].error->model_message.empty());

  // 2. non-std exception -> no ToolCall::error, fixed model text.
  CHECK(observed[1].id == "call-nonstd");
  CHECK(observed[1].is_error);
  CHECK(observed[1].result.text == R"({"error":"tool handler returned an error"})");
  CHECK_FALSE(observed[1].error.has_value());

  // 3. stashed reply then threw -> ErrorStage::exception won; stashed reply is dead.
  CHECK(observed[2].id == "call-stash-throw");
  CHECK(observed[2].is_error);
  REQUIRE(observed[2].error);
  CHECK(observed[2].error->tool_stage == schemacpp::ErrorStage::exception);
  CHECK(observed[2].error->message == "uncaught exception: failed after stash");
  REQUIRE(stashed_reply);
  CHECK_FALSE(stashed_reply->complete(TravelResult{.arrived = true, .place = "late"}));

  // 4. resolved inline then threw -> inline resolution stands.
  CHECK(observed[3].id == "call-resolve-throw");
  CHECK_FALSE(observed[3].is_error);
  CHECK(observed[3].result.text == R"({"arrived":true,"place":"kept"})");
  CHECK_FALSE(observed[3].error.has_value());

  // Verify no exception text ever reached the provider.
  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  CHECK_FALSE(requests[1].body.contains("secret crash detail"));
  CHECK_FALSE(requests[1].body.contains("failed after stash"));
  CHECK_FALSE(requests[1].body.contains("post-resolve"));
}

TEST_CASE("deferred results enforce tool byte limits and conversation byte limits") {
  SECTION("off-thread oversized result fails turn and cancels sibling deferred call") {
    auto config = test_config();
    config.limits.max_tool_result_bytes = 64;
    const auto two_calls = anthropic_tool_stream({
        {.id = "call-1", .name = "big", .arguments = R"({"value":1})"},
        {.id = "call-2", .name = "sibling", .arguments = R"({"value":2})"},
    });
    auto fixture = make_harness_fixture(config, {scripted_response(two_calls)});

    std::optional<harnesscpp::ToolReply<schemacpp::Json>> big_reply;
    std::optional<harnesscpp::ToolReply<schemacpp::Json>> sibling_reply;
    std::size_t observer_calls = 0;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;

    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("big"),
        [&big_reply](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          big_reply.emplace(std::move(reply));
        }));
    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("sibling"),
        [&sibling_reply](schemacpp::Json,
                         harnesscpp::ToolReply<schemacpp::Json> reply) {
          sibling_reply.emplace(std::move(reply));
        }));

    REQUIRE(fixture.harness.send(
        fixture.conversation, "Return oversized result",
        {
            .on_tool_call =
                [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
            .on_finished = [&](auto result) { outcome = std::move(result); },
        }));

    REQUIRE(pump_until(fixture.harness, [&] {
      return big_reply.has_value() && sibling_reply.has_value();
    }));

    bool sibling_stopped = false;
    const std::stop_callback on_sibling_stop{sibling_reply->stop_token(),
                                             [&] { sibling_stopped = true; }};
    bool resolved_big = false;
    {
      std::jthread resolver{[&resolved_big, reply = std::move(*big_reply)]() mutable {
        resolved_big = reply.complete(
            schemacpp::Json{.text = "\"" + std::string(200, 'x') + "\""});
      }};
    }
    CHECK(resolved_big);

    REQUIRE(pump_until(fixture.harness, [&] { return outcome.has_value(); }));
    REQUIRE_FALSE(*outcome);
    CHECK(outcome->error().category == harnesscpp::ErrorCategory::resource_limit);
    CHECK(observer_calls == 0);
    CHECK(sibling_stopped);
    CHECK(sibling_reply->cancelled());
    CHECK_FALSE(sibling_reply->complete(schemacpp::Json{.text = "{}"}));
    CHECK(fixture.conversation.empty());
  }

  SECTION("cumulative conversation byte limit fails across out-of-order deferred "
          "completions") {
    auto config = test_config();
    config.limits.max_tool_result_bytes = 512;
    config.limits.max_conversation_bytes = 260;
    const auto two_calls = anthropic_tool_stream({
        {.id = "call-1", .name = "part_a", .arguments = R"({"value":1})"},
        {.id = "call-2", .name = "part_b", .arguments = R"({"value":2})"},
    });
    auto fixture = make_harness_fixture(config, {scripted_response(two_calls)});

    std::optional<harnesscpp::ToolReply<schemacpp::Json>> reply_a;
    std::optional<harnesscpp::ToolReply<schemacpp::Json>> reply_b;
    std::size_t observer_calls = 0;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;

    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("part_a"),
        [&reply_a](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          reply_a.emplace(std::move(reply));
        }));
    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("part_b"),
        [&reply_b](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          reply_b.emplace(std::move(reply));
        }));

    REQUIRE(fixture.harness.send(
        fixture.conversation, "Fill budget",
        {
            .on_tool_call =
                [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
            .on_finished = [&](auto result) { outcome = std::move(result); },
        }));

    REQUIRE(pump_until(fixture.harness,
                       [&] { return reply_a.has_value() && reply_b.has_value(); }));

    // Each result fits max_tool_result_bytes individually, but the second pushes the
    // cumulative exchange past max_conversation_bytes.
    const std::string chunk = "\"" + std::string(120, 'z') + "\"";
    REQUIRE(reply_b->complete(schemacpp::Json{.text = chunk}));
    REQUIRE(pump_until(fixture.harness, [&] { return observer_calls == 1; }));
    REQUIRE(reply_a->complete(schemacpp::Json{.text = chunk}));

    REQUIRE(pump_until(fixture.harness, [&] { return outcome.has_value(); }));
    REQUIRE_FALSE(*outcome);
    CHECK(outcome->error().category == harnesscpp::ErrorCategory::resource_limit);
    CHECK(observer_calls == 1);
    CHECK(fixture.conversation.empty());
  }

  SECTION("invalid dynamic JSON from ToolReply becomes a bounded tool error") {
    auto fixture = make_harness_fixture(
        test_config(),
        {scripted_response(anthropic_tool_stream(
             {{.id = "call-1", .name = "raw", .arguments = R"({"value":1})"}})),
         scripted_response(anthropic_text_stream("recovered"))});

    std::optional<harnesscpp::ToolCall> observed;
    std::optional<harnesscpp::Completion> completion;
    std::jthread worker;
    bool worker_completed = false;
    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("raw"),
        [&](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          worker = std::jthread{[&, reply = std::move(reply)]() mutable {
            worker_completed = reply.complete(schemacpp::Json{.text = "{broken"});
          }};
        }));

    REQUIRE(fixture.harness.send(
        fixture.conversation, "Return invalid JSON",
        {
            .on_tool_call = [&](const harnesscpp::ToolCall& call) { observed = call; },
            .on_finished =
                [&](harnesscpp::Result<harnesscpp::Completion> result) {
                  REQUIRE(result);
                  completion = std::move(*result);
                },
        }));
    REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
    if (worker.joinable()) {
      worker.join();
    }
    CHECK(worker_completed);
    REQUIRE(observed);
    CHECK(observed->is_error);
    CHECK(observed->result.text == R"({"error":"tool handler returned invalid JSON"})");
    CHECK_FALSE(observed->error.has_value());
  }

  SECTION("deferred result larger than event queue limit still succeeds when it fits "
          "tool and conversation limits") {
    auto config = test_config();
    config.limits.max_queued_event_bytes_per_turn = 4096;
    const std::string payload = "\"" + std::string(16 * 1024, 'y') + "\"";
    auto fixture = make_harness_fixture(
        config,
        {scripted_response(anthropic_tool_stream(
             {{.id = "call-1", .name = "large", .arguments = R"({"value":1})"}})),
         scripted_response(anthropic_text_stream("ok"))});

    std::jthread worker;
    bool worker_completed = false;
    REQUIRE(fixture.harness.tools().add_deferred_dynamic(
        raw_tool_definition("large"),
        [&](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          worker = std::jthread{[&, payload, reply = std::move(reply)]() mutable {
            worker_completed = reply.complete(schemacpp::Json{.text = payload});
          }};
        }));

    const auto completion =
        fixture.harness.send_and_wait(fixture.conversation, "Return 16 KiB");
    if (worker.joinable()) {
      worker.join();
    }
    CHECK(worker_completed);
    REQUIRE(completion);
    CHECK(completion->text == "ok");
    CHECK(fixture.conversation.message_count() == 4);
  }
}

TEST_CASE("cancelling while a deferred tool is pending ends the turn at once and "
          "ignores late completion") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(anthropic_tool_stream(
                          {{.id = "call-1",
                            .name = "travel",
                            .arguments = R"({"destination":"far"})"}})),
                      scripted_response(anthropic_text_stream("fresh turn"))});

  std::optional<harnesscpp::ToolReply<TravelResult>> held;
  std::size_t observer_calls = 0;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;

  REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
      {.name = "travel", .description = "Long walk"},
      [&held](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        held.emplace(std::move(reply));
      }));

  auto turn = unwrap(fixture.harness.send(
      fixture.conversation, "Walk far away",
      {
          .on_tool_call =
              [&observer_calls](const harnesscpp::ToolCall&) { ++observer_calls; },
          .on_finished = [&](auto result) { outcome = std::move(result); },
      }));

  REQUIRE(pump_until(fixture.harness, [&] { return held.has_value(); }));
  CHECK_FALSE(held->cancelled());

  std::atomic<bool> stop_notified{false};
  const std::stop_callback stop_cb{
      held->stop_token(),
      [&] { stop_notified.store(true, std::memory_order_release); }};

  CHECK(turn.cancel());
  CHECK(stop_notified.load(std::memory_order_acquire));
  CHECK(held->cancelled());

  REQUIRE(pump_until(fixture.harness, [&] { return outcome.has_value(); }));
  REQUIRE_FALSE(*outcome);
  CHECK(outcome->error().category == harnesscpp::ErrorCategory::cancelled);
  CHECK(observer_calls == 0);
  CHECK(fixture.conversation.empty());
  CHECK_FALSE(fixture.conversation.busy());

  // Late completion from another thread does nothing and returns false.
  bool late_cancelled = false;
  bool late_complete = true;
  bool late_fail = true;
  {
    std::jthread late{[&, reply = std::move(*held)]() mutable {
      late_cancelled = reply.cancelled();
      late_complete = reply.complete(TravelResult{.arrived = true, .place = "far"});
      late_fail = reply.fail("late error");
    }};
  }
  CHECK(late_cancelled);
  CHECK_FALSE(late_complete);
  CHECK_FALSE(late_fail);
  static_cast<void>(fixture.harness.update());
  CHECK(observer_calls == 0);

  // Conversation remains usable for a subsequent turn.
  const auto follow_up =
      fixture.harness.send_and_wait(fixture.conversation, "Next question");
  REQUIRE(follow_up);
  CHECK(follow_up->text == "fresh turn");
}

TEST_CASE("resolving after Harness and Conversation destruction does nothing and "
          "returns false") {
  auto server = start_server();
  server.enqueue(scripted_response(anthropic_tool_stream(
      {{.id = "call-1", .name = "travel", .arguments = R"({"destination":"gone"})"}})));

  std::optional<harnesscpp::ToolReply<TravelResult>> held;
  std::atomic<bool> stop_notified{false};
  std::optional<std::stop_callback<std::move_only_function<void()>>> stop_cb;

  {
    auto config = test_config();
    config.base_url = server.url();
    auto conversation = harnesscpp::Conversation::create();
    auto harness = unwrap(harnesscpp::Harness::create(config));
    REQUIRE(harness.tools().add_deferred<TravelArgs>(
        {.name = "travel", .description = "Long walk"},
        [&held](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
          held.emplace(std::move(reply));
        }));

    auto turn = unwrap(harness.send(conversation, "Walk away"));
    REQUIRE(pump_until(harness, [&] { return held.has_value(); }));
    stop_cb.emplace(held->stop_token(),
                    [&] { stop_notified.store(true, std::memory_order_release); });
    CHECK_FALSE(held->cancelled());
    // Both harness and conversation are destroyed here while the reply is pending.
  }

  CHECK(stop_notified.load(std::memory_order_acquire));
  stop_cb.reset();
  REQUIRE(held);
  CHECK(held->cancelled());

  // Resolve and destroy from another thread after Harness and Conversation are gone.
  bool late_cancelled = false;
  bool late_complete = true;
  bool late_fail = true;
  {
    std::jthread late{[&, reply = std::move(*held)]() mutable {
      late_cancelled = reply.cancelled();
      late_complete = reply.complete(TravelResult{.arrived = true, .place = "after"});
      late_fail = reply.fail("after teardown");
    }};
  }
  CHECK(late_cancelled);
  CHECK_FALSE(late_complete);
  CHECK_FALSE(late_fail);
}

TEST_CASE("another conversation completes a turn while a deferred tool is pending") {
  auto config = test_config();
  // Even with one concurrent HTTP slot, a pending deferred tool holds no slot.
  config.limits.max_concurrent_requests = 1;
  auto server = start_server();

  auto first_round = scripted_response(anthropic_tool_stream(
      {{.id = "call-1", .name = "travel", .arguments = R"({"destination":"north"})"}}));
  first_round.match = "First character";
  server.enqueue(std::move(first_round));

  auto second_reply =
      scripted_response(anthropic_text_stream("Second finished first."));
  second_reply.match = "Second character";
  server.enqueue(std::move(second_reply));

  auto first_final = scripted_response(anthropic_text_stream("First finished later."));
  first_final.match = R"("tool_use_id":"call-1")";
  server.enqueue(std::move(first_final));

  config.base_url = server.url();
  auto harness = unwrap(harnesscpp::Harness::create(config));

  std::optional<harnesscpp::ToolReply<TravelResult>> held;
  REQUIRE(harness.tools().add_deferred<TravelArgs>(
      {.name = "travel", .description = "Long walk"},
      [&held](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        held.emplace(std::move(reply));
      }));

  auto first_conv = harnesscpp::Conversation::create();
  auto second_conv = harnesscpp::Conversation::create();
  std::optional<harnesscpp::Completion> first_done;
  std::optional<harnesscpp::Completion> second_done;

  auto first_turn = unwrap(harness.send(
      first_conv, "First character",
      {.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> result) {
        REQUIRE(result);
        first_done = std::move(*result);
      }}));

  // First turn reaches the deferred tool and yields the host loop.
  REQUIRE(pump_until(harness, [&] { return held.has_value(); }));
  CHECK(first_conv.busy());
  CHECK_FALSE(first_done.has_value());

  // Second conversation sends and completes its entire turn while first is pending.
  auto second_turn = unwrap(harness.send(
      second_conv, "Second character",
      {.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> result) {
        REQUIRE(result);
        second_done = std::move(*result);
      }}));
  REQUIRE(pump_until(harness, [&] { return second_done.has_value(); }));
  CHECK(second_done->text == "Second finished first.");
  CHECK(second_conv.message_count() == 2);
  CHECK_FALSE(second_conv.busy());
  CHECK_FALSE(first_done.has_value());

  // Now resolve the first conversation's deferred tool and finish it.
  REQUIRE(held->complete(TravelResult{.arrived = true, .place = "north"}));
  REQUIRE(pump_until(harness, [&] { return first_done.has_value(); }));
  CHECK(first_done->text == "First finished later.");
  CHECK(first_conv.message_count() == 4);
  CHECK_FALSE(first_conv.busy());
}

TEST_CASE("deferred tools honor strictness, compact mode, admission, limits, "
          "DecodeOptions, fail diagnostics, disconnect, and snapshots") {
  SECTION("strict and compact schemas, manifests, duplicate checks, and snapshots") {
    using schemacpp::SchemaMode::compact;
    using schemacpp::SchemaMode::strict;

    harnesscpp::ToolRegistry tools;
    REQUIRE(tools.add_deferred<StrictArgs, strict>(
        {.name = "strict_reflected", .description = "Strict reflected deferred tool"},
        [](StrictArgs, harnesscpp::ToolReply<void> reply) { reply.complete(); }));
    REQUIRE(tools.add_deferred<RouteArgs, compact>(
        {.name = "compact_reflected", .description = "Compact reflected deferred tool"},
        [](RouteArgs, harnesscpp::ToolReply<void> reply) { reply.complete(); }));
    REQUIRE(tools.add_deferred_dynamic(
        raw_tool_definition("strict_dynamic", true),
        [](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
          reply.complete(schemacpp::Json{.text = "{}"});
        }));

    // Duplicate against deferred or ordinary tool is rejected; empty handler rejected.
    const auto dup = tools.add<StrictArgs>(
        {.name = "strict_reflected", .description = "dup"}, [](StrictArgs) {});
    REQUIRE_FALSE(dup);
    CHECK(dup.error().category == harnesscpp::ErrorCategory::invalid_argument);

    const auto empty_handler = tools.add_deferred_dynamic(
        raw_tool_definition("empty"), harnesscpp::DeferredToolHandler{});
    REQUIRE_FALSE(empty_handler);
    CHECK(empty_handler.error().category ==
          harnesscpp::ErrorCategory::invalid_argument);

    const auto manifest = tools.to_json();
    REQUIRE(manifest);
    CHECK(manifest->text.contains(R"("name":"strict_reflected")"));
    CHECK(manifest->text.contains(R"("name":"compact_reflected")"));
    CHECK(manifest->text.contains(R"("$defs")"));
    CHECK(manifest->text.contains(R"("name":"strict_dynamic")"));

    // Verify wire request sends "strict":true for strict_reflected and strict_dynamic.
    auto server = start_server();
    server.enqueue(scripted_response(anthropic_text_stream("done")));
    auto config = test_config();
    config.base_url = server.url();
    auto harness = unwrap(harnesscpp::Harness::create(config, std::move(tools)));
    auto conversation = harnesscpp::Conversation::create();
    auto turn = unwrap(harness.send(conversation, "Check schemas"));
    // Added after send(): must not appear in the in-flight turn's snapshot.
    REQUIRE(harness.tools().add_deferred<StrictArgs>(
        {.name = "late_tool", .description = "Added after send"},
        [](StrictArgs, harnesscpp::ToolReply<void> reply) { reply.complete(); }));

    REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    const auto body = schemacpp::JsonView::parse(requests[0].body);
    REQUIRE(body);
    const auto sent_tools = body->find("tools");
    REQUIRE(sent_tools);
    REQUIRE(sent_tools->size() == 3);
    CHECK(sent_tools->at(0)->find("name")->string() == "strict_reflected");
    CHECK(sent_tools->at(0)->find("strict")->boolean() == true);
    CHECK(sent_tools->at(1)->find("name")->string() == "compact_reflected");
    CHECK_FALSE(sent_tools->at(1)->find("strict").has_value());
    CHECK(sent_tools->at(2)->find("name")->string() == "strict_dynamic");
    CHECK(sent_tools->at(2)->find("strict")->boolean() == true);
    CHECK_FALSE(requests[0].body.contains("late_tool"));
  }

  SECTION("admission, call limits, DecodeOptions, fail diagnostics, and return "
          "validation") {
    auto config = test_config();
    config.max_tool_calls_per_turn = 4;
    const auto batch = anthropic_tool_stream({
        {.id = "c1", .name = "coerced", .arguments = R"({"key":"ok","count":"7"})"},
        {.id = "c2", .name = "coerced", .arguments = R"({"key":"deny","count":1})"},
        {.id = "c3", .name = "coerced", .arguments = R"({"key":"fail","count":2})"},
        {.id = "c4", .name = "bad_port", .arguments = R"({"key":"p","count":0})"},
        {.id = "c5", .name = "coerced", .arguments = R"({"key":"over","count":3})"},
    });
    auto fixture = make_harness_fixture(
        config,
        {scripted_response(batch), scripted_response(anthropic_text_stream("done"))});

    std::size_t coerced_runs = 0;
    REQUIRE(fixture.harness.tools().add_deferred<StrictArgs>(
        {.name = "coerced", .description = "Accepts coerced counts"},
        [&coerced_runs](StrictArgs args, harnesscpp::ToolReply<std::int32_t> reply) {
          ++coerced_runs;
          if (args.key == "fail") {
            CHECK(reply.fail("cannot complete", "private host diagnostic"));
          } else {
            CHECK(reply.complete(args.count * 2));
          }
        },
        {.coerce_scalars = true}));
    REQUIRE(fixture.harness.tools().add_deferred<StrictArgs>(
        {.name = "bad_port", .description = "Returns invalid constrained port"},
        [](StrictArgs, harnesscpp::ToolReply<ValidPort> reply) {
          CHECK(reply.complete(ValidPort{.value = 0}));
        }));

    std::vector<harnesscpp::ToolCall> observed;
    std::optional<harnesscpp::Completion> completion;
    REQUIRE(fixture.harness.send(
        fixture.conversation, "Exercise gates",
        {
            .on_tool_request = [](const harnesscpp::ToolRequest& request)
                -> std::optional<harnesscpp::ToolRejection> {
              if (request.arguments.text.contains(R"("deny")")) {
                return harnesscpp::ToolRejection{.model_message = "denied by host"};
              }
              return std::nullopt;
            },
            .on_tool_call =
                [&observed](const harnesscpp::ToolCall& call) {
                  observed.push_back(call);
                },
            .on_finished =
                [&completion](harnesscpp::Result<harnesscpp::Completion> result) {
                  REQUIRE(result);
                  completion = std::move(*result);
                },
        }));

    REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
    CHECK(coerced_runs == 2); // c1 and c3 ran; c2 refused by hook, c5 refused by limit.
    CHECK(completion->rejected_tool_call_count == 2);
    REQUIRE(observed.size() == 5);

    CHECK_FALSE(observed[0].is_error);
    CHECK(observed[0].result.text == "14");

    CHECK(observed[1].is_error);
    CHECK(observed[1].result.text == R"({"error":"denied by host"})");

    CHECK(observed[2].is_error);
    CHECK(observed[2].result.text == R"({"error":"cannot complete"})");
    REQUIRE(observed[2].error);
    CHECK(observed[2].error->message == "private host diagnostic");

    CHECK(observed[3].is_error);
    CHECK(observed[3].result.text == R"({"error":"tool handler returned an error"})");
    REQUIRE(observed[3].error);
    CHECK(observed[3].error->tool_stage == schemacpp::ErrorStage::result_validation);

    CHECK(observed[4].is_error);
    CHECK(observed[4].result.text.contains("tool call limit"));

    const auto requests = fixture.server.requests();
    REQUIRE(requests.size() == 2);
    CHECK_FALSE(requests[1].body.contains("private host diagnostic"));
  }

  SECTION(
      "disconnect while deferred tool is pending commits history without callbacks") {
    auto fixture = make_harness_fixture(
        test_config(),
        {scripted_response(
             anthropic_tool_stream({{.id = "call-1",
                                     .name = "travel",
                                     .arguments = R"({"destination":"quiet"})"}})),
         scripted_response(anthropic_text_stream("committed silently"))});

    std::optional<harnesscpp::ToolReply<TravelResult>> held;
    std::size_t callbacks = 0;
    REQUIRE(fixture.harness.tools().add_deferred<TravelArgs>(
        {.name = "travel", .description = "Quiet walk"},
        [&held](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
          held.emplace(std::move(reply));
        }));

    auto turn = unwrap(fixture.harness.send(
        fixture.conversation, "Go quietly",
        {
            .on_tool_call = [&callbacks](const harnesscpp::ToolCall&) { ++callbacks; },
            .on_finished =
                [&callbacks](harnesscpp::Result<harnesscpp::Completion>) {
                  ++callbacks;
                },
        }));

    REQUIRE(pump_until(fixture.harness, [&] { return held.has_value(); }));
    CHECK(turn.disconnect());
    CHECK_FALSE(held->cancelled());
    CHECK(held->complete(TravelResult{.arrived = true, .place = "quiet"}));
    REQUIRE(pump_until(fixture.harness, [&turn] { return turn.finished(); }));

    CHECK(callbacks == 0);
    CHECK(fixture.conversation.message_count() == 4);
    CHECK_FALSE(fixture.conversation.busy());
  }
}

TEST_CASE("deferred typed argument decode staging matches synchronous add() for "
          "invalid inputs and invalid defaults") {
  const auto batch = anthropic_tool_stream({
      {.id = "sync-arg", .name = "sync_checked", .arguments = R"({"step":4})"},
      {.id = "def-arg", .name = "def_checked", .arguments = R"({"step":4})"},
      {.id = "sync-def", .name = "sync_default", .arguments = "{}"},
      {.id = "def-def", .name = "def_default", .arguments = "{}"},
  });
  auto fixture = make_harness_fixture(
      test_config(),
      {scripted_response(batch), scripted_response(anthropic_text_stream("done"))});

  std::size_t sync_runs = 0;
  std::size_t deferred_runs = 0;
  const schemacpp::DecodeOptions validate_defaults{.validate_defaults = true};

  REQUIRE(fixture.harness.tools().add<CheckedArgs>(
      {.name = "sync_checked", .description = "Sync checked"},
      [&sync_runs](CheckedArgs) { ++sync_runs; }));
  REQUIRE(fixture.harness.tools().add_deferred<CheckedArgs>(
      {.name = "def_checked", .description = "Deferred checked"},
      [&deferred_runs](CheckedArgs, harnesscpp::ToolReply<void> reply) {
        ++deferred_runs;
        reply.complete();
      }));
  REQUIRE(fixture.harness.tools().add<BadDefaultArgs>(
      {.name = "sync_default", .description = "Sync bad default"},
      [&sync_runs](BadDefaultArgs) { ++sync_runs; }, validate_defaults));
  REQUIRE(fixture.harness.tools().add_deferred<BadDefaultArgs>(
      {.name = "def_default", .description = "Deferred bad default"},
      [&deferred_runs](BadDefaultArgs, harnesscpp::ToolReply<void> reply) {
        ++deferred_runs;
        reply.complete();
      },
      validate_defaults));

  std::vector<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Completion> completion;
  REQUIRE(fixture.harness.send(
      fixture.conversation, "Validate deferred arguments",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(call);
              },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
  CHECK(sync_runs == 0);
  CHECK(deferred_runs == 0);
  REQUIRE(observed.size() == 4);

  const auto check_same_error = [](const harnesscpp::ToolCall& sync_call,
                                   const harnesscpp::ToolCall& deferred_call,
                                   const schemacpp::ErrorStage expected_stage) {
    CHECK(sync_call.is_error);
    CHECK(deferred_call.is_error);
    CHECK(deferred_call.result.text == sync_call.result.text);
    REQUIRE(sync_call.error);
    REQUIRE(deferred_call.error);
    CHECK(sync_call.error->tool_stage == expected_stage);
    CHECK(deferred_call.error->tool_stage == expected_stage);
    CHECK(deferred_call.error->category == sync_call.error->category);
    CHECK(deferred_call.error->message == sync_call.error->message);
    CHECK(deferred_call.error->model_message == sync_call.error->model_message);
    CHECK(deferred_call.error->issues == sync_call.error->issues);
    CHECK(deferred_call.error->issues_truncated == sync_call.error->issues_truncated);
  };

  // Invalid argument: ErrorStage::arguments, model-safe text only, host text kept.
  check_same_error(observed[0], observed[1], schemacpp::ErrorStage::arguments);
  CHECK(observed[1].result.text == R"({"error":"$.step must be odd"})");
  CHECK(observed[1].error->message == "$.step even step rejected on host");

  // Invalid default: ErrorStage::invalid_default, fixed model text, from_default set.
  check_same_error(observed[2], observed[3], schemacpp::ErrorStage::invalid_default);
  CHECK(observed[3].result.text == R"({"error":"tool handler returned an error"})");
  CHECK(observed[3].error->model_message.empty());
  REQUIRE(observed[3].error->issues.size() == 1);
  CHECK(observed[3].error->issues[0].from_default);

  // Private host diagnostic never reaches the provider.
  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  CHECK_FALSE(requests[1].body.contains("rejected on host"));
}

TEST_CASE("multiple deferred completions before update() obey per-turn queued byte "
          "accounting without double charging or stuck turns") {
  const auto three_calls = anthropic_tool_stream({
      {.id = "c1", .name = "t1", .arguments = R"({"value":1})"},
      {.id = "c2", .name = "t2", .arguments = R"({"value":2})"},
      {.id = "c3", .name = "t3", .arguments = R"({"value":3})"},
  });

  const auto run_batch = [&](harnesscpp::Config config, const bool expect_success,
                             auto&& resolve_all) {
    std::vector<ScriptedResponse> responses{scripted_response(three_calls)};
    if (expect_success) {
      responses.push_back(scripted_response(anthropic_text_stream("ok")));
    }
    auto fixture = make_harness_fixture(std::move(config), std::move(responses));

    std::vector<harnesscpp::ToolReply<schemacpp::Json>> replies;
    for (const auto name : {"t1", "t2", "t3"}) {
      REQUIRE(fixture.harness.tools().add_deferred_dynamic(
          raw_tool_definition(name),
          [&replies](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json> reply) {
            replies.push_back(std::move(reply));
          }));
    }

    std::vector<harnesscpp::ToolCall> observed;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;
    REQUIRE(fixture.harness.send(
        fixture.conversation, "run",
        {
            .on_tool_call =
                [&observed](const harnesscpp::ToolCall& call) {
                  observed.push_back(call);
                },
            .on_finished = [&](auto result) { outcome = std::move(result); },
        }));

    REQUIRE(pump_until(fixture.harness, [&] { return replies.size() == 3; }));
    // Resolve all three off-thread BEFORE update() runs so all three enter EventQueue
    // simultaneously. Record accept results on the worker and assert on the host.
    std::size_t accepted_count = 0;
    {
      std::jthread worker{[&] { accepted_count = resolve_all(replies); }};
    }
    CHECK(accepted_count == 3);

    REQUIRE(pump_until(fixture.harness, [&] { return outcome.has_value(); }));
    CHECK_FALSE(fixture.conversation.busy());
    return std::pair{std::move(*outcome), std::move(observed)};
  };

  SECTION("multiple deferred values within small max_conversation_bytes succeed") {
    auto config = test_config();
    config.limits.max_tool_result_bytes = 64;
    config.limits.max_conversation_bytes = 240;
    // Three 40-byte JSON strings fit together (3 * (40 + 2 + 1) = 129 B plus small
    // user/assistant/final messages <= 240 B).
    const std::string ok_json = "\"" + std::string(38, 'a') + "\"";
    auto [outcome, observed] = run_batch(config, true, [&](auto& replies) {
      std::size_t accepted = 0;
      for (auto& reply : replies) {
        accepted += reply.complete(schemacpp::Json{.text = ok_json}) ? 1 : 0;
      }
      return accepted;
    });
    REQUIRE(outcome);
    CHECK(outcome->text == "ok");
    CHECK(observed.size() == 3);
  }

  SECTION("multiple deferred values exceeding small max_conversation_bytes fail "
          "deterministically") {
    auto config = test_config();
    config.limits.max_tool_result_bytes = 120;
    config.limits.max_conversation_bytes = 240;
    // Each 100-byte JSON value fits max_tool_result_bytes (120), but 3 * 100 exceeds
    // remaining_exchange_bytes before update() consumes them.
    const std::string big_json = "\"" + std::string(98, 'b') + "\"";
    auto [outcome, observed] = run_batch(config, false, [&](auto& replies) {
      std::size_t accepted = 0;
      for (auto& reply : replies) {
        accepted += reply.complete(schemacpp::Json{.text = big_json}) ? 1 : 0;
      }
      return accepted;
    });
    REQUIRE_FALSE(outcome);
    CHECK(outcome.error().category == harnesscpp::ErrorCategory::resource_limit);
    CHECK(observed.size() < 3);
  }

  SECTION("multiple deferred errors within small max_queued_event_bytes_per_turn "
          "succeed") {
    auto config = test_config();
    config.limits.max_queued_event_bytes_per_turn = 4096; // 2048 B streamed budget.
    // Three errors of ~500 B total each (~1500 B <= 2048 B) all fit together.
    const std::string model_msg(20, 'm');
    const std::string host_msg(480, 'h');
    auto [outcome, observed] = run_batch(config, true, [&](auto& replies) {
      std::size_t accepted = 0;
      for (auto& reply : replies) {
        accepted += reply.fail(model_msg, host_msg) ? 1 : 0;
      }
      return accepted;
    });
    REQUIRE(outcome);
    CHECK(outcome->text == "ok");
    REQUIRE(observed.size() == 3);
    for (const auto& call : observed) {
      CHECK(call.is_error);
      REQUIRE(call.error);
      CHECK(call.error->message == host_msg);
    }
  }

  SECTION("multiple deferred errors exceeding small max_queued_event_bytes_per_turn "
          "fail deterministically") {
    auto config = test_config();
    config.limits.max_queued_event_bytes_per_turn = 4096; // 2048 B streamed budget.
    // Three errors of ~900 B each (~2700 B > 2048 B) overflow the queued error ledger
    // before update() runs and settle with resource_limit without hanging.
    const std::string model_msg(20, 'm');
    const std::string host_msg(900, 'h');
    auto [outcome, observed] = run_batch(config, false, [&](auto& replies) {
      std::size_t accepted = 0;
      for (auto& reply : replies) {
        accepted += reply.fail(model_msg, host_msg) ? 1 : 0;
      }
      return accepted;
    });
    REQUIRE_FALSE(outcome);
    CHECK(outcome.error().category == harnesscpp::ErrorCategory::resource_limit);
    CHECK(observed.size() < 3);
  }
}

TEST_CASE("throwing result validator in ToolReply<T>::complete is contained inline "
          "and off-thread") {
  const auto batch = anthropic_tool_stream({
      {.id = "inline-std", .name = "inline_throw", .arguments = R"({"step":1})"},
      {.id = "inline-nonstd", .name = "inline_throw", .arguments = R"({"step":2})"},
      {.id = "thread-std", .name = "thread_throw", .arguments = R"({"step":1})"},
      {.id = "thread-nonstd", .name = "thread_throw", .arguments = R"({"step":2})"},
  });
  auto fixture = make_harness_fixture(
      test_config(),
      {scripted_response(batch), scripted_response(anthropic_text_stream("ok"))});

  struct ModeArgs {
    std::int32_t step{};
  };

  std::vector<std::jthread> workers;
  std::atomic<std::size_t> off_thread_resolved{0};
  std::atomic<std::size_t> off_thread_second_call_failed{0};

  REQUIRE(fixture.harness.tools().add_deferred<ModeArgs>(
      {.name = "inline_throw", .description = "Completes inline with throwing result"},
      [](ModeArgs args, harnesscpp::ToolReply<ThrowingResult> reply) {
        CHECK(reply.complete(ThrowingResult{.mode = args.step}));
        // At-most-once: a second resolve after the contained exception returns false.
        CHECK_FALSE(reply.complete(ThrowingResult{.mode = 0}));
      }));
  REQUIRE(fixture.harness.tools().add_deferred<ModeArgs>(
      {.name = "thread_throw",
       .description = "Completes off-thread with throwing result"},
      [&](ModeArgs args, harnesscpp::ToolReply<ThrowingResult> reply) {
        workers.emplace_back([&, mode = args.step, reply = std::move(reply)]() mutable {
          if (reply.complete(ThrowingResult{.mode = mode})) {
            off_thread_resolved.fetch_add(1, std::memory_order_relaxed);
          }
          if (!reply.complete(ThrowingResult{.mode = 0})) {
            off_thread_second_call_failed.fetch_add(1, std::memory_order_relaxed);
          }
        });
      }));

  std::vector<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Completion> completion;
  REQUIRE(fixture.harness.send(
      fixture.conversation, "Validate throwing result types",
      {
          .on_tool_call =
              [&observed](const harnesscpp::ToolCall& call) {
                observed.push_back(call);
              },
          .on_finished =
              [&completion](harnesscpp::Result<harnesscpp::Completion> result) {
                REQUIRE(result);
                completion = std::move(*result);
              },
      }));

  REQUIRE(pump_until(fixture.harness, [&] { return completion.has_value(); }));
  workers.clear();
  CHECK(completion->text == "ok");
  CHECK(off_thread_resolved.load() == 2);
  CHECK(off_thread_second_call_failed.load() == 2);
  REQUIRE(observed.size() == 4);

  const auto find_call = [&](const std::string_view id) -> const harnesscpp::ToolCall& {
    const auto found = std::ranges::find(observed, id, &harnesscpp::ToolCall::id);
    REQUIRE(found != observed.end());
    return *found;
  };

  for (const auto id : {"inline-std", "thread-std"}) {
    const auto& call = find_call(id);
    CHECK(call.is_error);
    CHECK(call.result.text == R"({"error":"tool handler returned an error"})");
    REQUIRE(call.error);
    CHECK(call.error->category == harnesscpp::ErrorCategory::tool);
    CHECK(call.error->tool_stage == schemacpp::ErrorStage::exception);
    CHECK(call.error->message == "uncaught exception: secret validator boom");
    CHECK(call.error->model_message.empty());
  }
  for (const auto id : {"inline-nonstd", "thread-nonstd"}) {
    const auto& call = find_call(id);
    CHECK(call.is_error);
    CHECK(call.result.text == R"({"error":"tool handler returned an error"})");
    CHECK_FALSE(call.error.has_value());
  }

  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  CHECK_FALSE(requests[1].body.contains("secret validator boom"));
}

TEST_CASE("stop_callback during Harness shutdown observes torn-down state and cannot "
          "dispatch pending work") {
  const auto setup = [&](auto& server, auto& conversation, auto& held,
                         std::size_t& buffered_tool_runs, std::size_t& callback_runs) {
    server.enqueue(scripted_response(anthropic_tool_stream({
        {.id = "call-1", .name = "pending_tool", .arguments = R"({"destination":"a"})"},
        {.id = "call-2",
         .name = "buffered_tool",
         .arguments = R"({"destination":"b"})"},
    })));
    auto config = test_config();
    config.base_url = server.url();
    auto harness = unwrap(harnesscpp::Harness::create(config));
    REQUIRE(harness.tools().add_deferred<TravelArgs>(
        {.name = "pending_tool", .description = "Stays pending"},
        [&held](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
          held.emplace(std::move(reply));
        }));
    REQUIRE(harness.tools().add<TravelArgs>(
        {.name = "buffered_tool", .description = "Must never run during teardown"},
        [&buffered_tool_runs](TravelArgs) {
          ++buffered_tool_runs;
          return TravelResult{.arrived = true, .place = "never"};
        }));
    auto turn = unwrap(harness.send(
        conversation, "Shut down with pending work",
        {
            .on_tool_call =
                [&callback_runs](const harnesscpp::ToolCall&) { ++callback_runs; },
            .on_finished =
                [&callback_runs](harnesscpp::Result<harnesscpp::Completion>) {
                  ++callback_runs;
                },
        }));
    // Deliver only call-1 so call-2 remains buffered in pending_callbacks_.
    REQUIRE(pump_one_until(harness, [&] { return held.has_value(); }));
    CHECK(buffered_tool_runs == 0);
    CHECK(conversation.busy());
    return std::pair{std::move(harness), std::move(turn)};
  };

  SECTION("destruction clears Turn and Conversation state before stop_callback runs") {
    auto server = start_server();
    auto conversation = harnesscpp::Conversation::create();
    std::optional<harnesscpp::ToolReply<TravelResult>> held;
    std::size_t buffered_tool_runs = 0;
    std::size_t callback_runs = 0;
    auto [created, turn] =
        setup(server, conversation, held, buffered_tool_runs, callback_runs);
    auto harness = std::optional<harnesscpp::Harness>{std::move(created)};

    bool stop_fired = false;
    bool saw_reply_cancelled = false;
    bool late_complete_accepted = true;
    bool saw_turn_finished = false;
    bool saw_turn_cancel = true;
    bool saw_turn_disconnect = true;
    bool saw_conversation_busy = true;

    {
      const std::stop_callback on_stop{
          held->stop_token(), [&] {
            stop_fired = true;
            saw_reply_cancelled = held->cancelled();
            late_complete_accepted =
                held->complete(TravelResult{.arrived = true, .place = "late"});
            saw_turn_finished = turn.finished();
            saw_turn_cancel = turn.cancel();
            saw_turn_disconnect = turn.disconnect();
            saw_conversation_busy = conversation.busy();
          }};
      harness.reset();
    }

    CHECK(stop_fired);
    CHECK(saw_reply_cancelled);
    CHECK_FALSE(late_complete_accepted);
    CHECK(saw_turn_finished);
    CHECK_FALSE(saw_turn_cancel);
    CHECK_FALSE(saw_turn_disconnect);
    CHECK_FALSE(saw_conversation_busy);
    CHECK(buffered_tool_runs == 0);
    CHECK(callback_runs == 0);
    CHECK_FALSE(conversation.busy());
    CHECK(conversation.empty());
  }

  SECTION("move-assigning over an active Harness makes it inactive before "
          "stop_callback runs") {
    auto server = start_server();
    auto conversation = harnesscpp::Conversation::create();
    std::optional<harnesscpp::ToolReply<TravelResult>> held;
    std::size_t buffered_tool_runs = 0;
    std::size_t callback_runs = 0;
    auto [harness, turn] =
        setup(server, conversation, held, buffered_tool_runs, callback_runs);

    // Create a moved-from (inactive) Harness to overwrite `harness` legally.
    auto temp = unwrap(harnesscpp::Harness::create(test_config()));
    auto sink = std::move(temp);
    (void)sink;

    bool stop_fired = false;
    std::size_t teardown_update_delivered = 99;
    std::size_t teardown_update_remaining = 99;
    bool saw_harness_cancel = true;
    bool saw_harness_disconnect = true;
    std::optional<harnesscpp::ErrorCategory> send_during_teardown_error;

    {
      const std::stop_callback on_stop{
          held->stop_token(), [&] {
            stop_fired = true;
            const auto stats = harness.update();
            teardown_update_delivered = stats.callbacks_delivered;
            teardown_update_remaining = stats.events_remaining;
            saw_harness_cancel = harness.cancel(turn.id());
            saw_harness_disconnect = harness.disconnect(turn.id());
            if (const auto sent = harness.send(conversation, "during teardown");
                !sent) {
              send_during_teardown_error = sent.error().category;
            }
          }};
      // NOLINTNEXTLINE(bugprone-use-after-move)
      harness = std::move(temp);
    }

    CHECK(stop_fired);
    CHECK(teardown_update_delivered == 0);
    CHECK(teardown_update_remaining == 0);
    CHECK_FALSE(saw_harness_cancel);
    CHECK_FALSE(saw_harness_disconnect);
    CHECK(send_during_teardown_error == harnesscpp::ErrorCategory::invalid_state);
    CHECK(buffered_tool_runs == 0);
    CHECK(callback_runs == 0);
    CHECK_FALSE(conversation.busy());
    CHECK(conversation.empty());
  }

  SECTION("shutdown notifies stop tokens before destroying callback and tool "
          "captures") {
    auto server = start_server();
    server.enqueue(scripted_response(anthropic_tool_stream({
        {.id = "call-1", .name = "pending_tool", .arguments = R"({"destination":"a"})"},
        {.id = "call-2",
         .name = "buffered_tool",
         .arguments = R"({"destination":"b"})"},
    })));
    auto config = test_config();
    config.base_url = server.url();
    auto conversation = harnesscpp::Conversation::create();

    struct CallbackOwnedJob {
      std::mutex mutex{};
      std::condition_variable cv{};
      std::latch waiting{1};
      std::atomic<bool>* saw_cancelled{};
      std::vector<std::string>* order{};
      std::jthread worker{};

      ~CallbackOwnedJob() {
        if (worker.joinable()) {
          worker.join();
        }
        order->emplace_back("callback_capture_destroyed");
      }
    };

    struct ToolCapture {
      std::vector<std::string>* order{};
      ~ToolCapture() { order->emplace_back("tool_capture_destroyed"); }
    };

    std::atomic<bool> worker_saw_cancelled{false};
    std::vector<std::string> teardown_order;
    auto job = std::make_shared<CallbackOwnedJob>();
    job->saw_cancelled = &worker_saw_cancelled;
    job->order = &teardown_order;
    auto tool_capture = std::make_shared<ToolCapture>(&teardown_order);
    std::optional<harnesscpp::ToolReply<TravelResult>> held;
    std::size_t buffered_tool_runs = 0;

    auto harness =
        std::optional<harnesscpp::Harness>{unwrap(harnesscpp::Harness::create(config))};
    REQUIRE(harness->tools().add_deferred<TravelArgs>(
        {.name = "pending_tool", .description = "Stays pending"},
        [&held, tool_capture](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
          (void)tool_capture;
          held.emplace(std::move(reply));
        }));
    REQUIRE(harness->tools().add<TravelArgs>(
        {.name = "buffered_tool", .description = "Must never run during teardown"},
        [&buffered_tool_runs](TravelArgs) {
          ++buffered_tool_runs;
          return TravelResult{.arrived = true, .place = "never"};
        }));

    auto turn = unwrap(harness->send(
        conversation, "Callback owns worker thread",
        {.on_finished = [job](harnesscpp::Result<harnesscpp::Completion>) {}}));
    REQUIRE(pump_one_until(*harness, [&] { return held.has_value(); }));

    // Hand the reply to a thread owned exclusively by on_finished's capture.
    // Wait on a condition_variable woken by stop_callback (bounded by 1s so a
    // regression fails fast rather than hanging).
    const auto stop_token = held->stop_token();
    job->worker =
        std::jthread{[job_ptr = job.get(), reply = std::move(*held)]() mutable {
          const std::stop_callback wake{reply.stop_token(), [job_ptr] {
                                          {
                                            const std::scoped_lock lock{job_ptr->mutex};
                                          }
                                          job_ptr->cv.notify_one();
                                        }};
          job_ptr->waiting.count_down();
          std::unique_lock lock{job_ptr->mutex};
          job_ptr->cv.wait_for(lock, 1s, [&] { return reply.cancelled(); });
          job_ptr->saw_cancelled->store(reply.cancelled(), std::memory_order_release);
        }};
    job->waiting.wait();

    // Only on_finished now owns `job`, and only the registered tool owns
    // `tool_capture`. Destroying `harness` must signal stop before releasing either.
    job.reset();
    tool_capture.reset();
    CHECK_FALSE(worker_saw_cancelled.load(std::memory_order_acquire));

    {
      const std::stop_callback record_stop{
          stop_token, [&] { teardown_order.emplace_back("stop_notified"); }};
      harness.reset();
    }

    CHECK(worker_saw_cancelled.load(std::memory_order_acquire));
    CHECK(buffered_tool_runs == 0);
    CHECK(turn.finished());
    CHECK(teardown_order == std::vector<std::string>{"stop_notified",
                                                     "callback_capture_destroyed",
                                                     "tool_capture_destroyed"});
    CHECK_FALSE(conversation.busy());
    CHECK(conversation.empty());
  }

  SECTION("active-to-active move assignment tears down the retiring Harness before "
          "installing the replacement") {
    auto server = start_server();
    auto old_conv = harnesscpp::Conversation::create();
    auto new_conv = harnesscpp::Conversation::create();
    std::optional<harnesscpp::ToolReply<TravelResult>> old_reply;
    std::optional<harnesscpp::ToolReply<TravelResult>> new_reply;
    std::optional<harnesscpp::Completion> new_done;
    std::size_t old_buffered = 0;
    std::size_t old_callbacks = 0;

    auto [harness, old_turn] =
        setup(server, old_conv, old_reply, old_buffered, old_callbacks);

    // Create a second active Harness whose first turn has the exact same TurnId (1).
    auto new_tool_stream = scripted_response(
        anthropic_tool_stream({{.id = "call-new",
                                .name = "pending_tool",
                                .arguments = R"({"destination":"new"})"}}));
    new_tool_stream.match = "New harness turn";
    server.enqueue(std::move(new_tool_stream));
    auto new_final = scripted_response(anthropic_text_stream("replacement finished"));
    new_final.match = R"("tool_use_id":"call-new")";
    server.enqueue(std::move(new_final));

    auto config = test_config();
    config.base_url = server.url();
    auto replacement = unwrap(harnesscpp::Harness::create(config));
    REQUIRE(replacement.tools().add_deferred<TravelArgs>(
        {.name = "pending_tool", .description = "Stays pending"},
        [&new_reply](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
          new_reply.emplace(std::move(reply));
        }));
    auto new_turn = unwrap(replacement.send(
        new_conv, "New harness turn",
        {.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> result) {
          REQUIRE(result);
          new_done = std::move(*result);
        }}));
    REQUIRE(old_turn.id() == new_turn.id());
    REQUIRE(pump_until(replacement, [&] { return new_reply.has_value(); }));

    bool old_stop_fired = false;
    bool old_cancel_accepted = true;
    bool old_disconnect_accepted = true;
    std::size_t old_update_delivered = 99;
    {
      const std::stop_callback on_old_stop{
          old_reply->stop_token(), [&] {
            old_stop_fired = true;
            // Calling into `harness` during retirement must see an inactive Harness
            // and must not reach `replacement`'s same-ID turn.
            old_cancel_accepted = harness.cancel(old_turn.id());
            old_disconnect_accepted = harness.disconnect(old_turn.id());
            old_update_delivered = harness.update().callbacks_delivered;
          }};
      harness = std::move(replacement);
    }

    CHECK(old_stop_fired);
    CHECK_FALSE(old_cancel_accepted);
    CHECK_FALSE(old_disconnect_accepted);
    CHECK(old_update_delivered == 0);
    CHECK(old_buffered == 0);
    CHECK(old_callbacks == 0);
    CHECK_FALSE(old_conv.busy());
    CHECK(old_turn.finished());

    // Self-move assignment leaves the live replacement Harness and its turn intact.
    auto& self = harness;
    harness = std::move(self);
    CHECK_FALSE(new_reply->cancelled());
    CHECK_FALSE(new_turn.finished());
    CHECK(new_conv.busy());

    // Resolving the replacement's pending reply completes its turn cleanly.
    CHECK(new_reply->complete(TravelResult{.arrived = true, .place = "new"}));
    REQUIRE(pump_until(harness, [&] { return new_done.has_value(); }));
    CHECK(new_done->text == "replacement finished");
    CHECK(new_conv.message_count() == 4);
    CHECK_FALSE(new_conv.busy());
  }
}

TEST_CASE("concurrent cancellation and off-thread resolution always yields one clean "
          "outcome") {
  auto server = start_server();
  auto config = test_config();
  config.base_url = server.url();
  auto harness = unwrap(harnesscpp::Harness::create(config));
  auto conversation = harnesscpp::Conversation::create();

  std::mutex held_mutex;
  std::optional<harnesscpp::ToolReply<TravelResult>> held;
  REQUIRE(harness.tools().add_deferred<TravelArgs>(
      {.name = "travel", .description = "Race test"},
      [&](TravelArgs, harnesscpp::ToolReply<TravelResult> reply) {
        const std::scoped_lock lock{held_mutex};
        held.emplace(std::move(reply));
      }));

  for (std::size_t round = 0; round < 30; ++round) {
    CAPTURE(round);
    const auto tag = "[race-" + std::to_string(round) + "]";
    auto tool_reply = scripted_response(
        anthropic_tool_stream({{.id = "c-" + std::to_string(round),
                                .name = "travel",
                                .arguments = R"({"destination":"race"})"}}));
    tool_reply.match = tag;
    server.enqueue(std::move(tool_reply));

    auto final_reply = scripted_response(anthropic_text_stream("completed"));
    final_reply.match = R"("tool_use_id":"c-)" + std::to_string(round) + R"(")";
    server.enqueue(std::move(final_reply));

    const auto before_messages = conversation.message_count();
    std::size_t outcomes = 0;
    bool completed = false;
    auto turn = unwrap(harness.send(
        conversation, tag,
        {.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> result) {
          ++outcomes;
          completed = result.has_value();
          CHECK((completed ||
                 result.error().category == harnesscpp::ErrorCategory::cancelled));
        }}));

    REQUIRE(pump_until(harness, [&] {
      const std::scoped_lock lock{held_mutex};
      return held.has_value();
    }));

    harnesscpp::ToolReply<TravelResult> reply;
    {
      const std::scoped_lock lock{held_mutex};
      reply = std::move(*held);
      held.reset();
    }

    std::latch ready{1};
    std::jthread resolver{[&, reply = std::move(reply)]() mutable {
      ready.wait();
      static_cast<void>(reply.complete(TravelResult{.arrived = true, .place = "race"}));
    }};
    ready.count_down();
    if (round % 2 == 0) {
      std::this_thread::yield();
    }
    static_cast<void>(turn.cancel());
    resolver.join();

    REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));
    CHECK(outcomes == 1);
    CHECK_FALSE(conversation.busy());
    CHECK(conversation.message_count() == before_messages + (completed ? 4 : 0));
  }
}
