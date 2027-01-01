#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace harnesscpp::test_support;

namespace {

const std::string anthropic_stream =
    anthropic_text_stream("Hello runtime.", "msg_integration");

[[nodiscard]] ScriptedResponse successful_response() {
  return scripted_response(anthropic_stream, "request-integration");
}

// Sends nothing until the server is released, so a test can act while exactly
// one transfer is in flight.
[[nodiscard]] ScriptedResponse held_response() {
  auto response = scripted_response(anthropic_stream, "controlled-request");
  response.hold = true;
  return response;
}

} // namespace

TEST_CASE("destroying a previous Harness preserves the current turn's busy flag") {
  auto current = make_harness_fixture(test_config(), {held_response()});
  auto& conversation = current.conversation;
  auto previous = make_harness_fixture(test_config(), {successful_response()});
  std::optional first{std::move(previous.harness)};
  auto completed = first->send(conversation, "First");
  REQUIRE(completed);
  REQUIRE(pump_until(*first, [&] { return completed->finished(); }));

  auto active = current.harness.send(conversation, "Second");
  REQUIRE(active);
  REQUIRE(current.server.wait_for_request(1));
  first.reset();
  CHECK(conversation.busy());
  auto duplicate = current.harness.send(conversation, "Duplicate");
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().category == harnesscpp::ErrorCategory::busy);
  current.server.release();
  REQUIRE(pump_until(current.harness, [&] { return active->finished(); }));
  CHECK_FALSE(conversation.busy());
}

TEST_CASE("public async path streams and commits only inside update") {
  auto fixture = make_harness_fixture(test_config(), {successful_response()});

  std::string streamed;
  std::string completed;
  std::thread::id callback_thread{};
  auto turn_result = fixture.harness.send(
      fixture.conversation, "Question",
      {
          .on_text_delta =
              [&streamed](const std::string_view text) { streamed.append(text); },
          .on_finished =
              [&completed,
               &callback_thread](harnesscpp::Result<harnesscpp::Completion> finished) {
                REQUIRE(finished);
                completed = finished->text;
                callback_thread = std::this_thread::get_id();
              },
      });
  REQUIRE(turn_result);

  CHECK(completed.empty());
  REQUIRE(pump_until(fixture.harness, [&completed] { return !completed.empty(); }));
  CHECK(streamed == "Hello runtime.");
  CHECK(completed == "Hello runtime.");
  CHECK(callback_thread == std::this_thread::get_id());
  CHECK(fixture.conversation.message_count() == 2);
  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 1);
  CHECK(requests.front().body.find("Question") != std::string::npos);
  CHECK(requests.front().body.find("sanitized-test-key") == std::string::npos);
}

TEST_CASE("accepted failure uses one async error channel and commits nothing") {
  auto config = test_config();
  config.retry.max_attempts = 1;
  auto fixture = make_harness_fixture(config, {{
                                                  .status = 503,
                                                  .body_chunks = {"scripted failure"},
                                              }});

  auto completion = fixture.harness.send_and_wait(fixture.conversation, "Question");
  REQUIRE_FALSE(completion);
  CHECK(completion.error().category == harnesscpp::ErrorCategory::network);
  CHECK(completion.error().turn_id.has_value());
  CHECK(completion.error().attempt == 1);
  CHECK(fixture.conversation.empty());
}

TEST_CASE("busy conversations and queued cancellation issue no second transfer") {
  auto config = test_config();
  config.limits.max_pending_turns = 2;
  auto fixture = make_harness_fixture(config, {held_response()});
  auto second_conversation = harnesscpp::Conversation::create();

  bool first_completed = false;
  bool second_cancelled = false;
  auto first = fixture.harness.send(
      fixture.conversation, "First",
      {
          .on_finished =
              [&first_completed](harnesscpp::Result<harnesscpp::Completion> finished) {
                first_completed = finished.has_value();
              },
      });
  REQUIRE(first);
  REQUIRE(fixture.server.wait_for_request(1));
  auto busy = fixture.harness.send(fixture.conversation, "Duplicate");
  REQUIRE_FALSE(busy);
  CHECK(busy.error().category == harnesscpp::ErrorCategory::busy);
  auto second = fixture.harness.send(
      second_conversation, "Second",
      {
          .on_finished =
              [&second_cancelled](harnesscpp::Result<harnesscpp::Completion> finished) {
                second_cancelled =
                    !finished &&
                    finished.error().category == harnesscpp::ErrorCategory::cancelled;
              },
      });
  REQUIRE(second);
  CHECK(second->cancel());

  fixture.server.release();
  REQUIRE(
      pump_until(fixture.harness, [&] { return first_completed && second_cancelled; }));
  CHECK(fixture.server.requests().size() == 1);
  CHECK(fixture.conversation.message_count() == 2);
  CHECK(second_conversation.empty());
}

TEST_CASE("serialized turns begin in FIFO order with one active transfer") {
  auto config = test_config();
  config.limits.max_pending_turns = 3;
  auto fixture = make_harness_fixture(
      config, {held_response(), successful_response(), successful_response()});
  auto second_conversation = harnesscpp::Conversation::create();
  auto third_conversation = harnesscpp::Conversation::create();

  std::size_t completed = 0;
  const auto count_completion = [&completed] {
    return harnesscpp::TurnCallbacks{
        .on_finished =
            [&completed](harnesscpp::Result<harnesscpp::Completion> finished) {
              completed += static_cast<std::size_t>(finished.has_value());
            },
    };
  };
  auto first = fixture.harness.send(fixture.conversation, "First FIFO request",
                                    count_completion());
  REQUIRE(first);
  REQUIRE(fixture.server.wait_for_request(1));
  auto second = fixture.harness.send(second_conversation, "Second FIFO request",
                                     count_completion());
  auto third = fixture.harness.send(third_conversation, "Third FIFO request",
                                    count_completion());
  REQUIRE(second);
  REQUIRE(third);
  CHECK(fixture.server.requests().size() == 1);

  fixture.server.release();
  REQUIRE(pump_until(fixture.harness, [&completed] { return completed == 3; }));

  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 3);
  CHECK(requests[0].body.find("First FIFO request") != std::string::npos);
  CHECK(requests[1].body.find("Second FIFO request") != std::string::npos);
  CHECK(requests[2].body.find("Third FIFO request") != std::string::npos);
}

TEST_CASE("pending-turn admission limit rejects before acceptance") {
  auto config = test_config();
  config.limits.max_pending_turns = 1;
  auto fixture = make_harness_fixture(config, {held_response()});
  auto second_conversation = harnesscpp::Conversation::create();

  bool completed = false;
  auto first = fixture.harness.send(
      fixture.conversation, "First",
      {
          .on_finished =
              [&completed](harnesscpp::Result<harnesscpp::Completion> finished) {
                completed = finished.has_value();
              },
      });
  REQUIRE(first);
  REQUIRE(fixture.server.wait_for_request(1));
  auto rejected = fixture.harness.send(second_conversation, "Second");
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == harnesscpp::ErrorCategory::resource_limit);
  fixture.server.release();
  REQUIRE(pump_until(fixture.harness, [&completed] { return completed; }));
}

TEST_CASE("dropping a Turn detaches without cancelling its callbacks or commit") {
  auto fixture = make_harness_fixture(test_config(), {successful_response()});

  bool completed = false;
  {
    auto turn = fixture.harness.send(
        fixture.conversation, "Detached",
        {
            .on_finished =
                [&completed](harnesscpp::Result<harnesscpp::Completion> finished) {
                  completed = finished.has_value();
                },
        });
    REQUIRE(turn);
  }

  REQUIRE(pump_until(fixture.harness, [&completed] { return completed; }));
  CHECK(fixture.conversation.message_count() == 2);
}
