#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>

using namespace std::chrono_literals;
using namespace harnesscpp::test_support;

namespace {

using Clock = std::chrono::steady_clock;

// Each promptness test interrupts several transfers and bounds their total, so one
// stall of a loaded machine cannot fail it. An interruption takes a few milliseconds.
// One that the worker is not woken for waits for libcurl's own once-a-second timer.
constexpr std::size_t interruptions = 5;
constexpr auto prompt_total = interruptions * 250ms;

// The defaults on purpose: no bound is lowered to make an interruption look prompt.
[[nodiscard]] harnesscpp::Config default_config(const ScriptedServer& server) {
  return {.base_url = server.url(), .api_key = "test-key", .model = "test-model"};
}

[[nodiscard]] ScriptedResponse held_answer() {
  auto response = scripted_response(anthropic_text_stream("answer"));
  response.hold = true;
  return response;
}

// Sends one turn, cancels it as soon as `in_flight` holds, and returns how long the
// host then pumped until the turn was over.
template <typename Predicate>
[[nodiscard]] Clock::duration time_to_cancel(harnesscpp::Harness& harness,
                                             harnesscpp::Conversation& conversation,
                                             Predicate&& in_flight) {
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  auto turn = unwrap(harness.send(
      conversation, "question",
      {.on_finished = [&finished](harnesscpp::Result<harnesscpp::Completion> result) {
        finished = std::move(result);
      }}));
  REQUIRE(in_flight());

  const auto started = Clock::now();
  CHECK(turn.cancel());
  REQUIRE(pump_until(harness, [&finished] { return finished.has_value(); }));
  const auto elapsed = Clock::now() - started;

  REQUIRE_FALSE(*finished);
  CHECK(finished->error().category == harnesscpp::ErrorCategory::cancelled);
  CHECK_FALSE(conversation.busy());
  CHECK(conversation.empty());
  return elapsed;
}

} // namespace

TEST_CASE("cancelling a silent request is prompt and leaves the Conversation usable") {
  auto server = start_server();
  auto config = default_config(server);
  // Nothing releases the held answers, so the cancel alone has to end each transfer.
  // With one slot, the next request arrives only if it did.
  config.limits.max_concurrent_requests = 1;
  auto harness = unwrap(harnesscpp::Harness::create(config));
  auto conversation = harnesscpp::Conversation::create();

  Clock::duration total{};
  for (std::size_t count = 1; count <= interruptions; ++count) {
    server.enqueue(held_answer());
    total += time_to_cancel(harness, conversation,
                            [&] { return server.wait_for_request(count); });
  }
  CHECK(total < prompt_total);

  server.enqueue(scripted_response(anthropic_text_stream("answer")));
  const auto completion = harness.send_and_wait(conversation, "question");
  REQUIRE(completion);
  CHECK(completion->text == "answer");
  CHECK(conversation.message_count() == 2);
}

TEST_CASE("cancelling a request that is still connecting is prompt") {
  auto server = start_server();
  auto config = default_config(server);
  // The server speaks plain HTTP and waits for a request line, so a TLS client gets
  // no reply to its hello and never finishes connecting.
  config.base_url.replace(0, std::string{"http"}.size(), "https");
  auto harness = unwrap(harnesscpp::Harness::create(config));
  auto conversation = harnesscpp::Conversation::create();

  Clock::duration total{};
  for (std::size_t count = 1; count <= interruptions; ++count) {
    total += time_to_cancel(harness, conversation, [&] {
      return pump_until(harness,
                        [&] { return server.accepted_connections() == count; });
    });
  }
  CHECK(total < prompt_total);
  CHECK(server.requests().empty());
}

TEST_CASE("destroying a Harness mid-transfer does not wait for the server") {
  auto server = start_server();
  auto conversation = harnesscpp::Conversation::create();

  Clock::duration total{};
  for (std::size_t count = 1; count <= interruptions; ++count) {
    server.enqueue(held_answer());
    std::optional harness{unwrap(harnesscpp::Harness::create(default_config(server)))};
    const auto turn = unwrap(harness->send(conversation, "question"));
    REQUIRE(server.wait_for_request(count));

    const auto started = Clock::now();
    harness.reset();
    total += Clock::now() - started;
    CHECK(turn.finished());
    CHECK_FALSE(conversation.busy());
  }
  CHECK(total < prompt_total);

  server.enqueue(scripted_response(anthropic_text_stream("answer")));
  auto harness = unwrap(harnesscpp::Harness::create(default_config(server)));
  CHECK(harness.send_and_wait(conversation, "question"));
  CHECK(conversation.message_count() == 2);
}

TEST_CASE("a cancel that races with the response yields exactly one outcome") {
  auto server = start_server();
  auto harness = unwrap(harnesscpp::Harness::create(default_config(server)));
  auto conversation = harnesscpp::Conversation::create();

  for (std::size_t round = 0; round < 50; ++round) {
    CAPTURE(round);
    server.enqueue(held_answer());
    const auto committed = conversation.message_count();
    std::size_t outcomes = 0;
    bool completed = false;
    auto turn = unwrap(harness.send(
        conversation, "question",
        {.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> result) {
          ++outcomes;
          completed = result.has_value();
          CHECK((completed ||
                 result.error().category == harnesscpp::ErrorCategory::cancelled));
        }}));
    REQUIRE(server.wait_for_request(round + 1));

    // Each round cancels a little later, so the rounds sweep the cancel across the
    // arrival of the response and the end of the transfer.
    const auto cancel_at = Clock::now() + round * 10us;
    server.release();
    while (Clock::now() < cancel_at) {
    }
    static_cast<void>(turn.cancel());
    REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));

    CHECK(outcomes == 1);
    CHECK_FALSE(conversation.busy());
    CHECK(conversation.message_count() == committed + (completed ? 2 : 0));
  }
}

TEST_CASE("cancelling before the server answers never commits the response") {
  auto server = start_server();
  auto harness = unwrap(harnesscpp::Harness::create(default_config(server)));
  auto conversation = harnesscpp::Conversation::create();

  for (std::size_t round = 1; round <= 20; ++round) {
    CAPTURE(round);
    // Bracket the tag so an unconsumed release for round-1 cannot match round-10.
    const auto tag = "[round-" + std::to_string(round) + "]";
    auto response = held_answer();
    response.match = tag;
    server.enqueue(std::move(response));
    std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;
    auto turn = unwrap(harness.send(
        conversation, tag,
        {.on_finished = [&outcome](harnesscpp::Result<harnesscpp::Completion> result) {
          outcome = std::move(result);
        }}));
    REQUIRE(server.wait_for_request(round));

    CHECK(turn.cancel());
    server.release(tag);
    REQUIRE(pump_until(harness, [&outcome] { return outcome.has_value(); }));
    REQUIRE_FALSE(*outcome);
    CHECK(outcome->error().category == harnesscpp::ErrorCategory::cancelled);
    CHECK(conversation.empty());
    CHECK_FALSE(conversation.busy());
  }
}
