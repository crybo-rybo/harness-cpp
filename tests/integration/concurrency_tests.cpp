#include "support/harness_test_support.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace harnesscpp::test_support;

namespace {

using Clock = std::chrono::steady_clock;

// Far above what these steps take, and far below the back-offs and holds they must not
// wait for.
constexpr auto prompt = 5s;

// One conversation with one turn. The callbacks write here, so it stays in place.
struct Chat {
  Chat(harnesscpp::Harness& harness, std::string text)
      : turn(unwrap(harness.send(
            conversation, std::move(text),
            {
                .on_text_delta =
                    [this](const std::string_view delta) { streamed += delta; },
                .on_finished =
                    [this](harnesscpp::Result<harnesscpp::Completion> finished) {
                      CHECK_FALSE(outcome);
                      outcome = std::move(finished);
                    },
            }))) {}

  [[nodiscard]] bool completed() const { return outcome && outcome->has_value(); }
  [[nodiscard]] std::optional<harnesscpp::ErrorCategory> failure() const {
    return outcome && !*outcome ? std::optional{outcome->error().category}
                                : std::nullopt;
  }

  std::string streamed{};
  std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome{};
  harnesscpp::Conversation conversation{harnesscpp::Conversation::create()};
  harnesscpp::Turn turn;
};

// The answer to the request whose body contains `match`.
[[nodiscard]] ScriptedResponse answer_to(std::string match, const bool hold = false) {
  auto response = scripted_response(anthropic_text_stream("answer to " + match));
  response.match = std::move(match);
  response.hold = hold;
  return response;
}

constexpr bool held = true;

} // namespace

TEST_CASE("a turn completes while another turn's response is held") {
  auto fixture = make_harness_fixture(test_config(),
                                      {answer_to("alpha", held), answer_to("beta")});
  Chat alpha{fixture.harness, "alpha"};
  REQUIRE(fixture.server.wait_for_request(1));

  Chat beta{fixture.harness, "beta"};
  REQUIRE(pump_until(fixture.harness, [&beta] { return beta.completed(); }));
  CHECK(beta.streamed == "answer to beta");
  CHECK_FALSE(alpha.outcome);

  fixture.server.release();
  REQUIRE(pump_until(fixture.harness, [&alpha] { return alpha.completed(); }));
  CHECK(alpha.streamed == "answer to alpha");
}

TEST_CASE("a turn in its retry back-off holds no slot and cancels promptly") {
  auto config = test_config();
  // One slot: the second request can only go out once the first turn waits.
  config.limits.max_concurrent_requests = 1;
  config.retry.max_attempts = 2;
  config.retry.initial_backoff = 30s;
  config.retry.max_backoff = 30s;
  config.retry.max_elapsed = 60s;
  auto fixture = make_harness_fixture(
      config, {{.match = "alpha", .status = 503}, answer_to("beta")});
  Chat alpha{fixture.harness, "alpha"};
  Chat beta{fixture.harness, "beta"};
  REQUIRE(pump_until(fixture.harness, [&beta] { return beta.completed(); }));
  CHECK_FALSE(alpha.outcome);

  const auto started = Clock::now();
  CHECK(alpha.turn.cancel());
  REQUIRE(pump_until(fixture.harness, [&alpha] { return alpha.outcome.has_value(); }));
  CHECK(Clock::now() - started < prompt);
  CHECK(alpha.failure() == harnesscpp::ErrorCategory::cancelled);
  CHECK_FALSE(alpha.turn.cancel());
  CHECK(alpha.conversation.empty());
  CHECK(fixture.server.requests().size() == 2);
}

TEST_CASE("a retry expires while another request holds the only slot") {
  auto config = test_config();
  config.limits.max_concurrent_requests = 1;
  config.retry.max_attempts = 2;
  config.retry.initial_backoff = 30ms;
  config.retry.max_backoff = 30ms;
  config.retry.max_elapsed = 250ms;
  auto fixture =
      make_harness_fixture(config, {{.match = "retrying", .status = 503, .hold = true},
                                    answer_to("busy", held),
                                    answer_to("retrying")});
  Chat retrying{fixture.harness, "retrying"};
  REQUIRE(fixture.server.wait_for_request(1));
  Chat busy{fixture.harness, "busy"};
  fixture.server.release("retrying");
  REQUIRE(fixture.server.wait_for_request(2));

  REQUIRE(pump_until(fixture.harness, [&] { return retrying.outcome.has_value(); }));
  REQUIRE(retrying.failure() == harnesscpp::ErrorCategory::network);
  CHECK(retrying.outcome->error().http_status == 503);
  CHECK(retrying.outcome->error().attempt == 1);
  CHECK_FALSE(busy.outcome);
  fixture.server.release("busy");
  REQUIRE(pump_until(fixture.harness, [&] { return busy.completed(); }));
  CHECK(fixture.server.requests().size() == 2);
}

TEST_CASE("an eligible retry waits for a slot and remains cancellable") {
  auto config = test_config();
  config.limits.max_concurrent_requests = 1;
  config.retry.max_attempts = 2;
  config.retry.initial_backoff = 0ms;
  auto fixture =
      make_harness_fixture(config, {{.match = "retrying", .status = 503, .hold = true},
                                    answer_to("busy", held),
                                    answer_to("retrying")});
  Chat retrying{fixture.harness, "retrying"};
  REQUIRE(fixture.server.wait_for_request(1));
  // Queue the other turn first. With zero backoff the retry is already due
  // when the server receives the other turn's request.
  Chat busy{fixture.harness, "busy"};
  fixture.server.release("retrying");
  REQUIRE(fixture.server.wait_for_request(2));
  REQUIRE(fixture.server.requests()[1].body.contains("busy"));

  SECTION("a free slot starts the retry") {
    fixture.server.release("busy");
    REQUIRE(pump_until(fixture.harness,
                       [&] { return busy.completed() && retrying.completed(); }));
    CHECK(retrying.outcome->value().attempt_count == 2);
    CHECK(fixture.server.requests().size() == 3);
  }
  SECTION("cancelling removes the retry from the queue") {
    REQUIRE(retrying.turn.cancel());
    REQUIRE(pump_until(fixture.harness, [&] { return retrying.outcome.has_value(); }));
    CHECK(retrying.failure() == harnesscpp::ErrorCategory::cancelled);
    fixture.server.release("busy");
    REQUIRE(pump_until(fixture.harness, [&] { return busy.completed(); }));
    CHECK(fixture.server.requests().size() == 2);
  }
}

TEST_CASE("the request cap holds and frees its slots in the order of arrival") {
  auto config = test_config();
  config.limits.max_concurrent_requests = 2;
  auto fixture = make_harness_fixture(
      config, {answer_to("alpha", held), answer_to("beta", held),
               answer_to("gamma", held), answer_to("delta", held)});
  auto& [server, harness, unused] = fixture;
  Chat alpha{harness, "alpha"};
  Chat beta{harness, "beta"};
  Chat gamma{harness, "gamma"};
  Chat delta{harness, "delta"};
  REQUIRE(server.wait_for_request(2));
  // A pass never depends on this wait. It gives a third request time to show up.
  CHECK_FALSE(server.wait_for_request(3, 100ms));

  server.release("beta");
  REQUIRE(pump_until(harness, [&beta] { return beta.completed(); }));
  REQUIRE(server.wait_for_request(3));
  CHECK(server.requests()[2].body.contains("gamma"));
  // A cancelled turn gives its slot back at once.
  CHECK(alpha.turn.cancel());
  REQUIRE(server.wait_for_request(4));
  CHECK(server.requests()[3].body.contains("delta"));

  server.release("gamma");
  server.release("delta");
  REQUIRE(pump_until(harness, [&] {
    return alpha.outcome && gamma.completed() && delta.completed();
  }));
  CHECK(alpha.failure() == harnesscpp::ErrorCategory::cancelled);
}

TEST_CASE("cancelling one of several turns leaves the others running") {
  auto fixture = make_harness_fixture(
      test_config(),
      {answer_to("alpha", held), answer_to("beta", held), answer_to("gamma", held)});
  Chat alpha{fixture.harness, "alpha"};
  Chat beta{fixture.harness, "beta"};
  Chat gamma{fixture.harness, "gamma"};
  REQUIRE(fixture.server.wait_for_request(3));

  CHECK(beta.turn.cancel());
  REQUIRE(pump_until(fixture.harness, [&beta] { return beta.outcome.has_value(); }));
  CHECK(beta.failure() == harnesscpp::ErrorCategory::cancelled);
  CHECK_FALSE(alpha.outcome);
  CHECK_FALSE(gamma.outcome);

  fixture.server.release("alpha");
  fixture.server.release("gamma");
  REQUIRE(pump_until(fixture.harness,
                     [&] { return alpha.completed() && gamma.completed(); }));
}

TEST_CASE("a failing transfer leaves the others alone") {
  auto config = test_config();
  config.limits.max_queued_event_bytes_per_turn = 4096;
  // The host does not take this text away in time, so the queue refuses it and the
  // transfer ends from inside libcurl's callback.
  auto overflowing = scripted_response(anthropic_text_stream(std::string(8192, 'x')));
  overflowing.match = "overflow";
  auto fixture =
      make_harness_fixture(config, {answer_to("steady", held),
                                    std::move(overflowing),
                                    {.match = "broken",
                                     .body_chunks = {anthropic_text_stream("cut")},
                                     .close_after_chunks = 0}});
  Chat steady{fixture.harness, "steady"};
  REQUIRE(fixture.server.wait_for_request(1));
  Chat overflow{fixture.harness, "overflow"};
  Chat broken{fixture.harness, "broken"};

  REQUIRE(
      pump_until(fixture.harness, [&] { return overflow.outcome && broken.outcome; }));
  CHECK(overflow.failure() == harnesscpp::ErrorCategory::resource_limit);
  CHECK(broken.failure() == harnesscpp::ErrorCategory::network);
  CHECK_FALSE(steady.outcome);

  fixture.server.release();
  REQUIRE(pump_until(fixture.harness, [&steady] { return steady.completed(); }));
  CHECK(steady.streamed == "answer to steady");
}

TEST_CASE("destroying a Harness ends every turn at once") {
  auto server = start_server();
  auto config = test_config();
  config.base_url = server.url();
  config.limits.max_concurrent_requests = 2;
  config.retry.max_attempts = 2;
  config.retry.initial_backoff = 30s;
  config.retry.max_backoff = 30s;
  config.retry.max_elapsed = 60s;
  server.enqueue({.match = "backing off", .status = 503});
  server.enqueue(answer_to("first held", held));
  server.enqueue(answer_to("second held", held));
  std::optional harness{unwrap(harnesscpp::Harness::create(config))};

  // The third request proves that the first turn has reached its back-off.
  std::vector<std::unique_ptr<Chat>> chats;
  for (const auto* const text :
       {"backing off", "first held", "second held", "waiting for a slot"}) {
    chats.push_back(std::make_unique<Chat>(*harness, text));
  }
  REQUIRE(server.wait_for_request(3));

  const auto started = Clock::now();
  harness.reset();
  CHECK(Clock::now() - started < prompt);
  for (const auto& chat : chats) {
    CHECK(chat->turn.finished());
    CHECK_FALSE(chat->conversation.busy());
    CHECK_FALSE(chat->outcome);
  }
  CHECK(server.requests().size() == 3);
}

TEST_CASE("a retrying turn wakes on schedule while another turn is held") {
  auto config = test_config();
  config.retry.max_attempts = 2;
  config.retry.initial_backoff = 30ms;
  config.retry.max_backoff = 50ms;
  config.retry.max_elapsed = 5s;
  auto fixture = make_harness_fixture(config, {answer_to("held", held),
                                               {.match = "retrying", .status = 503},
                                               answer_to("retrying")});
  Chat held_turn{fixture.harness, "held"};
  REQUIRE(fixture.server.wait_for_request(1));

  Chat retrying{fixture.harness, "retrying"};
  REQUIRE(pump_until(fixture.harness, [&retrying] { return retrying.completed(); }));
  CHECK(retrying.streamed == "answer to retrying");
  CHECK(retrying.outcome->value().attempt_count == 2);
  CHECK_FALSE(held_turn.outcome);

  fixture.server.release("held");
  REQUIRE(pump_until(fixture.harness, [&held_turn] { return held_turn.completed(); }));
  CHECK(held_turn.streamed == "answer to held");
}
