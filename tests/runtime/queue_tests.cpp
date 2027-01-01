#include "core/model.hpp"
#include "runtime/queue.hpp"
#include "runtime/worker_messages.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <latch>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

TEST_CASE("payload byte accounting saturates instead of wrapping") {
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  CHECK(harnesscpp::detail::saturating_payload_add(maximum - 1, 2) == maximum);
}

TEST_CASE("payload accounting sums text, tool call, and tool result blocks") {
  const harnesscpp::Message message{
      .role = harnesscpp::Role::assistant,
      .content =
          {
              harnesscpp::TextBlock{.text = "abc"},
              harnesscpp::ToolCallBlock{
                  .id = "id",
                  .name = "tool",
                  .arguments = {.text = "input"},
              },
              harnesscpp::ToolResultBlock{
                  .tool_call_id = "ref",
                  .result = {.text = "json"},
                  .is_error = true,
              },
          },
  };
  constexpr std::size_t message_bytes = 3 + 2 + 4 + 5 + 3 + 4 + sizeof(bool);
  CHECK(harnesscpp::detail::message_payload_bytes(message) == message_bytes);
  // A completion is charged only its correlation id: the exchange it carries
  // was already reserved against the Conversation budget.
  const harnesscpp::detail::WorkerEvent event{harnesscpp::detail::CompletionEvent{
      .turn_id = {.value = 201},
      .transcript = {message},
      .attempt_count = 1,
      .provider_request_id = "req",
  }};
  CHECK(harnesscpp::detail::event_payload_bytes(event) ==
        std::string_view{"req"}.size());
}

TEST_CASE("payload accounting reports the turn and bytes of every event kind") {
  const auto turn_id = harnesscpp::TurnId{.value = 202};
  const harnesscpp::detail::WorkerEvent text{
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "text"}};
  const harnesscpp::detail::WorkerEvent error{harnesscpp::detail::ErrorEvent{
      .turn_id = turn_id,
      .error =
          {
              .message = "message",
              .provider_detail = "detail",
              .provider_message = "explained",
              .provider_request_id = "request",
              .issues = {{.kind = schemacpp::IssueKind::unknown_member,
                          .path = {std::string{"obj"}},
                          .reason = "unknown",
                          .unknown_key = "extra"}},
          },
  }};
  const harnesscpp::detail::WorkerEvent answer{harnesscpp::detail::AnswerEvent{
      .turn_id = turn_id, .answer = schemacpp::Json{.text = R"({"a":1})"}}};
  const harnesscpp::detail::WorkerEvent cancelled{
      harnesscpp::detail::CancelledEvent{.turn_id = turn_id}};
  CHECK(harnesscpp::detail::event_turn_id(text) == turn_id);
  CHECK(harnesscpp::detail::event_payload_bytes(text) == 4);
  CHECK(harnesscpp::detail::event_payload_bytes(error) == 29 + 3 + 7 + 5);
  CHECK(harnesscpp::detail::event_payload_bytes(answer) == 7);
  CHECK(harnesscpp::detail::event_payload_bytes(cancelled) == 0);
}

TEST_CASE("event queue joins a delta to its turn's newest event only") {
  using harnesscpp::detail::ErrorEvent;
  using harnesscpp::detail::TextDeltaEvent;
  harnesscpp::detail::EventQueue queue;
  const auto first = harnesscpp::TurnId{.value = 203};
  const auto second = harnesscpp::TurnId{.value = 204};
  REQUIRE(queue.push(TextDeltaEvent{.turn_id = first, .text = "a"}, 16));
  REQUIRE(queue.push(TextDeltaEvent{.turn_id = second, .text = "b"}, 16));
  // The other turn's delta in between does not keep the text apart.
  REQUIRE(queue.push(TextDeltaEvent{.turn_id = first, .text = "c"}, 16));
  CHECK(queue.size() == 2);
  REQUIRE(queue.push(ErrorEvent{.turn_id = first, .error = {.message = "e"}}, 16));
  // Text never moves ahead of its own turn's newer event.
  REQUIRE(queue.push(TextDeltaEvent{.turn_id = first, .text = "d"}, 16));
  CHECK(queue.size() == 4);

  const auto joined = queue.try_pop();
  REQUIRE(joined);
  CHECK(std::get<TextDeltaEvent>(*joined).turn_id == first);
  CHECK(std::get<TextDeltaEvent>(*joined).text == "ac");
}

TEST_CASE("event queue admits or rejects a ToolCallEvent batch atomically") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 231};
  auto make_call = [turn_id](std::string id) {
    return harnesscpp::detail::ToolCallEvent{
        .turn_id = turn_id,
        .call = {.id = std::move(id), .name = "fn", .arguments = {.text = "{}"}},
    };
  };
  const auto one_call_bytes = harnesscpp::detail::event_payload_bytes(
      harnesscpp::detail::WorkerEvent{make_call("c1")});

  std::vector<harnesscpp::detail::ToolCallEvent> oversized;
  oversized.push_back(make_call("c1"));
  oversized.push_back(make_call("c2"));
  CHECK_FALSE(queue.push_batch(std::move(oversized), one_call_bytes * 2 - 1));
  CHECK(queue.size() == 0);

  std::vector<harnesscpp::detail::ToolCallEvent> accepted;
  accepted.push_back(make_call("c1"));
  accepted.push_back(make_call("c2"));
  REQUIRE(queue.push_batch(std::move(accepted), one_call_bytes * 2));
  CHECK(queue.size() == 2);
  const auto first = queue.try_pop();
  REQUIRE(first);
  CHECK(std::get<harnesscpp::detail::ToolCallEvent>(*first).call.id == "c1");
  CHECK_FALSE(queue.push_batch({make_call("c3")}, one_call_bytes * 2));
  queue.release(*first);
  CHECK(queue.push_batch({make_call("c3")}, one_call_bytes * 2));
}

TEST_CASE("event queue charges and releases ToolCallEvent argument_error bytes") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 232};
  harnesscpp::Error argument_error{
      .category = harnesscpp::ErrorCategory::tool,
      .message = "the arguments must be one JSON object",
      .model_message = "the arguments must be one JSON object",
  };
  const auto error_bytes =
      harnesscpp::detail::event_payload_bytes(harnesscpp::detail::WorkerEvent{
          harnesscpp::detail::ErrorEvent{.turn_id = turn_id, .error = argument_error}});
  auto make_bad_call = [&] {
    return harnesscpp::detail::ToolCallEvent{
        .turn_id = turn_id,
        .call = {.id = "c1", .name = "fn", .arguments = {.text = "{}"}},
        .argument_error = argument_error,
    };
  };
  const auto expected =
      harnesscpp::detail::content_payload_bytes(make_bad_call().call) + error_bytes;
  CHECK(harnesscpp::detail::event_payload_bytes(
            harnesscpp::detail::WorkerEvent{make_bad_call()}) == expected);
  CHECK_FALSE(queue.push_batch({make_bad_call()}, expected - 1));
  CHECK(queue.size() == 0);
  REQUIRE(queue.push_batch({make_bad_call()}, expected));
  const auto popped = queue.try_pop();
  REQUIRE(popped);
  queue.release(*popped);
  CHECK(queue.push_batch({make_bad_call()}, expected));
}

TEST_CASE("event queue batch honors a reduced limit after ownership transfers") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 233};
  REQUIRE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "1234"}, 4));
  REQUIRE(queue.try_pop());
  std::vector<harnesscpp::detail::ToolCallEvent> batch{{.turn_id = turn_id}};
  CHECK_FALSE(queue.push_batch(std::move(batch), 3));
}

TEST_CASE("event queue rejects coalescing against a reduced byte limit") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 205};
  REQUIRE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "1234"}, 4));
  CHECK_FALSE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "x"}, 3));
  CHECK_FALSE(queue.push(harnesscpp::detail::CancelledEvent{.turn_id = turn_id}, 3));
}

TEST_CASE("event queue rejects a coalesced delta beyond remaining capacity") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 206};
  REQUIRE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "123"}, 4));
  CHECK_FALSE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "xy"}, 4));
}

TEST_CASE("a rejected push charges the turn nothing") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 210};
  // Nothing has ever been queued for this turn, so a refusal must leave the
  // ledger exactly as it found it and a push of the whole budget must still fit.
  CHECK_FALSE(
      queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id,
                                                    .text = std::string(9, 'x')},
                 8));
  REQUIRE(queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id,
                                                        .text = std::string(8, 'x')},
                     8));
  CHECK(queue.size() == 1);

  // A refusal against a turn that has queued bytes leaves that charge alone: the
  // exact remainder still fits afterwards.
  const auto other = harnesscpp::TurnId{.value = 211};
  REQUIRE(queue.push(
      harnesscpp::detail::ErrorEvent{.turn_id = other, .error = {.message = "123"}},
      8));
  CHECK_FALSE(queue.push(
      harnesscpp::detail::ErrorEvent{.turn_id = other, .error = {.message = "123456"}},
      8));
  REQUIRE(queue.push(
      harnesscpp::detail::ErrorEvent{.turn_id = other, .error = {.message = "12345"}},
      8));
  CHECK(queue.size() == 3);
}

TEST_CASE("event queue release retains and then clears remaining accounting") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 209};
  REQUIRE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "first"}, 16));
  auto first = queue.try_pop();
  REQUIRE(first);
  REQUIRE(queue.push(
      harnesscpp::detail::ErrorEvent{.turn_id = turn_id, .error = {.message = "last"}},
      16));
  auto last = queue.try_pop();
  REQUIRE(last);
  queue.release(*first);
  CHECK_FALSE(
      queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id,
                                                    .text = std::string(13, 'x')},
                 16));
  queue.release(*last);
  REQUIRE(queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id,
                                                        .text = std::string(16, 'x')},
                     16));
  queue.release(harnesscpp::TurnId{.value = 999}, 1);
}
TEST_CASE("event queue wait_for_data returns for queued and newly pushed data") {
  harnesscpp::detail::EventQueue queue;
  REQUIRE(
      queue.push(harnesscpp::detail::CancelledEvent{.turn_id = {.value = 211}}, 16));
  queue.wait_for_data();
  REQUIRE(queue.try_pop());

  std::latch waiter_started{1};
  std::atomic<bool> unblocked{false};
  std::jthread waiter{[&] {
    waiter_started.count_down();
    queue.wait_for_data();
    unblocked.store(true, std::memory_order_release);
  }};
  waiter_started.wait();
  REQUIRE(
      queue.push(harnesscpp::detail::CancelledEvent{.turn_id = {.value = 212}}, 16));
  waiter.join();
  CHECK(unblocked.load(std::memory_order_acquire));
  const auto popped = queue.try_pop();
  REQUIRE(popped);
  CHECK(std::get<harnesscpp::detail::CancelledEvent>(*popped).turn_id.value == 212);
}

TEST_CASE("event queue push_deferred wakes wait_for_data and respects close_deferred") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 213};
  // Deferred tool results carry zero streamed-event bytes so they never eat into
  // the worker's per-turn streamed event quota.
  const harnesscpp::detail::WorkerEvent sample{
      harnesscpp::detail::DeferredToolResultEvent{
          .turn_id = turn_id,
          .call = {.id = "call-1", .name = "slow", .arguments = {.text = "{}"}},
          .outcome = {.kind = harnesscpp::detail::DeferredOutcomeKind::value,
                      .value = {.text = std::string(1024, 'x')}},
      }};
  CHECK(harnesscpp::detail::event_turn_id(sample) == turn_id);
  CHECK(harnesscpp::detail::event_payload_bytes(sample) == 0);

  std::latch waiter_started{1};
  std::atomic<bool> unblocked{false};
  std::jthread waiter{[&] {
    waiter_started.count_down();
    queue.wait_for_data();
    unblocked.store(true, std::memory_order_release);
  }};
  waiter_started.wait();
  REQUIRE(queue.push_deferred(harnesscpp::detail::DeferredToolResultEvent{
      .turn_id = turn_id,
      .call = {.id = "call-1", .name = "slow", .arguments = {.text = "{}"}},
      .outcome = {.kind = harnesscpp::detail::DeferredOutcomeKind::value,
                  .value = {.text = R"({"ok":true})"}},
  }));
  waiter.join();
  CHECK(unblocked.load(std::memory_order_acquire));
  const auto popped = queue.try_pop();
  REQUIRE(popped);
  const auto* resolved =
      std::get_if<harnesscpp::detail::DeferredToolResultEvent>(&*popped);
  REQUIRE(resolved != nullptr);
  CHECK(resolved->call.id == "call-1");
  CHECK(resolved->outcome.value.text == R"({"ok":true})");

  queue.close_deferred();
  CHECK_FALSE(queue.push_deferred(harnesscpp::detail::DeferredToolResultEvent{
      .turn_id = turn_id,
  }));
  CHECK(queue.size() == 0);
}
