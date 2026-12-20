#include "runtime_test_support.hpp"

#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace harnesscpp::test_support;

namespace {

// An error whose 128-byte diagnostic stays charged to its turn until delivery
// releases it.
[[nodiscard]] harnesscpp::detail::ErrorEvent
oversized_error(const harnesscpp::TurnId turn_id) {
  return {
      .turn_id = turn_id,
      .error =
          {
              .category = harnesscpp::ErrorCategory::resource_limit,
              .message = std::string(128, 'a'),
              .turn_id = turn_id,
          },
  };
}

// A completion carrying far more transcript than the queue budget would allow
// if the transcript were charged to it.
[[nodiscard]] harnesscpp::detail::CompletionEvent
large_completion(const harnesscpp::TurnId turn_id) {
  return {
      .turn_id = turn_id,
      .transcript = {harnesscpp::Message{
          .role = harnesscpp::Role::assistant,
          .content = {harnesscpp::TextBlock{
              .text = std::string(4096, 'a'),
          }},
      }},
      .finish_reason = harnesscpp::FinishReason::completed,
      .attempt_count = 1,
      .provider_request_id = "request-id",
  };
}

// The pump derives the callback text while committing, before the transcript
// moves into the Conversation, so these cases drive real deliveries rather
// than invoking the route directly.
[[nodiscard]] std::string delivered_text(PumpFixture& fixture, const std::uint64_t id,
                                         std::vector<harnesscpp::Message> transcript) {
  std::string observed;
  bool delivered = false;
  const auto route = fixture.add(
      id, {
              .callbacks =
                  {
                      .on_finished =
                          [&observed, &delivered](
                              harnesscpp::Result<harnesscpp::Completion> done) {
                            REQUIRE(done);
                            observed = done->text;
                            delivered = true;
                          },
                  },
          });
  static_cast<void>(fixture.push_and_update(harnesscpp::detail::CompletionEvent{
      .turn_id = route->id(),
      .transcript = std::move(transcript),
      .finish_reason = harnesscpp::FinishReason::completed,
  }));
  REQUIRE(delivered);
  return observed;
}

} // namespace

TEST_CASE("bounded terminal push preserves the per-turn event byte limit") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 101};
  constexpr std::size_t limit = 5;

  REQUIRE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "1234"}, limit));
  CHECK_FALSE(queue.push(
      harnesscpp::detail::ErrorEvent{
          .turn_id = turn_id,
          .error =
              {
                  .category = harnesscpp::ErrorCategory::resource_limit,
                  .message = "xy",
              },
      },
      limit));
  CHECK(queue.size() == 1);

  REQUIRE(queue.push(
      harnesscpp::detail::ErrorEvent{
          .turn_id = turn_id,
          .error =
              {
                  .category = harnesscpp::ErrorCategory::resource_limit,
                  .message = "x",
              },
      },
      limit));
  CHECK(queue.size() == 2);
  CHECK_FALSE(queue.push(
      harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id, .text = "z"}, limit));
}

// Delivery credits the bytes measured when the event arrived, so the per-turn
// ledger drains exactly. An error is the terminal event that exercises this,
// because a completion is charged only its correlation id.
TEST_CASE("delivering a terminal error releases the originally accounted queue bytes") {
  PumpFixture fixture;
  std::optional<harnesscpp::Error> delivered_error;
  const auto route = fixture.add(
      102, {
               .callbacks =
                   {
                       .on_finished =
                           [&delivered_error](
                               harnesscpp::Result<harnesscpp::Completion> done) {
                             if (!done) {
                               delivered_error = std::move(done.error());
                             }
                           },
                   },
           });

  const auto stats = fixture.push_and_update(oversized_error(route->id()), 256);
  CHECK(stats.callbacks_delivered == 1);
  REQUIRE(delivered_error);
  CHECK(delivered_error->category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(fixture.conversation->messages->empty());

  // The 128 diagnostic bytes returned to the ledger, so a 256-byte delta fits
  // again under the same per-turn limit.
  REQUIRE(fixture.push_delta(route->id(), std::string(256, 'b'), 256));
}

TEST_CASE("a queued completion consumes only its correlation id bytes") {
  harnesscpp::detail::EventQueue queue;
  const auto turn_id = harnesscpp::TurnId{.value = 106};
  constexpr std::size_t limit = 256 + std::string_view{"request-id"}.size();

  REQUIRE(queue.push(large_completion(turn_id), limit));

  CHECK(queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = turn_id,
                                                      .text = std::string(256, 'c')},
                   limit));
}

TEST_CASE("events enqueued by a callback wait for the next pump update") {
  PumpFixture fixture;
  std::string delivered;
  bool second_enqueue_succeeded = false;
  const auto turn_id = harnesscpp::TurnId{.value = 103};
  const auto route = fixture.add(
      turn_id.value, {
                         .callbacks =
                             {
                                 .on_text_delta =
                                     [&delivered, &second_enqueue_succeeded, &fixture,
                                      turn_id](const std::string_view text) {
                                       delivered.append(text);
                                       if (text == "first") {
                                         second_enqueue_succeeded =
                                             fixture.push_delta(turn_id, "second");
                                       }
                                     },
                             },
                     });

  const auto first = fixture.push_and_update(
      harnesscpp::detail::TextDeltaEvent{.turn_id = route->id(), .text = "first"});
  CHECK(second_enqueue_succeeded);
  CHECK(first.callbacks_delivered == 1);
  CHECK(first.events_remaining == 1);
  CHECK(delivered == "first");

  const auto second = fixture.update();
  CHECK(second.callbacks_delivered == 1);
  CHECK(second.events_remaining == 0);
  CHECK(delivered == "firstsecond");
}

TEST_CASE("a rejected reentrant pump update reports an exhausted budget") {
  PumpFixture fixture;
  std::optional<harnesscpp::UpdateStats> nested;
  bool queued_during_callback = false;
  const auto turn_id = harnesscpp::TurnId{.value = 104};
  const auto route = fixture.add(
      turn_id.value, {
                         .callbacks =
                             {
                                 .on_text_delta =
                                     [&fixture, &nested, &queued_during_callback,
                                      turn_id](const std::string_view text) {
                                       if (text == "delta") {
                                         queued_during_callback =
                                             fixture.push_delta(turn_id, "later");
                                         nested = fixture.update();
                                       }
                                     },
                             },
                     });

  const auto outer = fixture.push_and_update(
      harnesscpp::detail::TextDeltaEvent{.turn_id = route->id(), .text = "delta"});
  CHECK(queued_during_callback);
  CHECK(outer.callbacks_delivered == 1);
  CHECK(outer.events_remaining == 1);
  CHECK_FALSE(outer.budget_exhausted);
  REQUIRE(nested);
  // The rejection is observable only through budget_exhausted. It delivers
  // nothing and leaves an event queued while the outer pump owns delivery.
  CHECK(nested->budget_exhausted);
  CHECK(nested->callbacks_delivered == 0);
  CHECK(nested->events_remaining == 1);
  CHECK(fixture.update().callbacks_delivered == 1);
}

TEST_CASE("completion callback text concatenates only the final message text blocks") {
  PumpFixture fixture;

  CHECK(delivered_text(fixture, 402, {}).empty());
  CHECK(delivered_text(fixture, 403,
                       {harnesscpp::Message{
                           .role = harnesscpp::Role::assistant,
                           .content = {tool_call("worker", "call-worker")},
                       }})
            .empty());
  CHECK(delivered_text(fixture, 404,
                       {harnesscpp::Message{
                           .role = harnesscpp::Role::assistant,
                           .content = {harnesscpp::TextBlock{.text = "first "},
                                       tool_call("worker", "call-worker"),
                                       harnesscpp::TextBlock{.text = "second"}},
                       }}) == "first second");
}

TEST_CASE("a delivered terminal carries its whole payload to on_finished") {
  PumpFixture fixture;
  std::optional<harnesscpp::Completion> completed;
  const auto completing = fixture.add(
      406,
      {
          .callbacks =
              {
                  .on_finished =
                      [&completed](harnesscpp::Result<harnesscpp::Completion> outcome) {
                        REQUIRE(outcome);
                        completed = std::move(*outcome);
                      },
              },
      });
  CHECK(fixture
            .push_and_update(
                completion_event(completing->id(), {.text = "final answer",
                                                    .attempt_count = 3,
                                                    .provider_request_id = "req-4242"}))
            .callbacks_delivered == 1);

  REQUIRE(completed);
  CHECK(completed->turn_id == completing->id());
  CHECK(completed->text == "final answer");
  CHECK(completed->provider_request_id == "req-4242");
  CHECK(completed->attempt_count == 3);
  CHECK(completed->finish_reason == harnesscpp::FinishReason::completed);

  std::optional<harnesscpp::Error> failed;
  const auto failing = fixture.add(
      407,
      {
          .callbacks =
              {
                  .on_finished =
                      [&failed](harnesscpp::Result<harnesscpp::Completion> outcome) {
                        REQUIRE_FALSE(outcome);
                        failed = std::move(outcome.error());
                      },
              },
      });
  CHECK(fixture
            .push_and_update(harnesscpp::detail::ErrorEvent{
                .turn_id = failing->id(),
                .error =
                    {
                        .category = harnesscpp::ErrorCategory::rate_limit,
                        .attempt = 2,
                        .message = "upstream refused",
                        .provider_detail = "overloaded_error",
                        .turn_id = failing->id(),
                        .provider_request_id = "req-9",
                        .model_message = "try again later",
                    },
            })
            .callbacks_delivered == 1);

  REQUIRE(failed);
  CHECK(failed->category == harnesscpp::ErrorCategory::rate_limit);
  CHECK(failed->attempt == 2);
  CHECK(failed->message == "upstream refused");
  CHECK(failed->provider_detail == "overloaded_error");
  CHECK(failed->turn_id == failing->id());
  CHECK(failed->provider_request_id == "req-9");
  CHECK(failed->model_message == "try again later");

  std::optional<harnesscpp::Error> cancelled;
  const auto cancelling = fixture.add(
      408,
      {
          .callbacks =
              {
                  .on_finished =
                      [&cancelled](harnesscpp::Result<harnesscpp::Completion> outcome) {
                        REQUIRE_FALSE(outcome);
                        cancelled = std::move(outcome.error());
                      },
              },
      });
  CHECK(fixture
            .push_and_update(
                harnesscpp::detail::CancelledEvent{.turn_id = cancelling->id()})
            .callbacks_delivered == 1);

  // Cancellation surfaces as a terminal error carrying the cancelled turn.
  REQUIRE(cancelled);
  CHECK(cancelled->category == harnesscpp::ErrorCategory::cancelled);
  CHECK(cancelled->turn_id == cancelling->id());
}

TEST_CASE("a callback limit reports an exhausted budget only when work remains") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> second;
  std::string first_text;
  std::string second_text;
  const auto first = fixture.add(
      408, {
               .callbacks =
                   {
                       .on_text_delta =
                           [&](const std::string_view delta) { first_text += delta; },
                   },
           });
  second = fixture.add(
      409, {
               .callbacks =
                   {
                       .on_text_delta =
                           [&](const std::string_view delta) { second_text += delta; },
                   },
           });
  REQUIRE(fixture.push_delta(first->id(), "first"));
  REQUIRE(fixture.push_delta(second->id(), "second"));

  // One delivery of two: the second entry is still deliverable, so the limit
  // was what stopped the call.
  const auto limited = fixture.update({.max_callbacks = 1});
  CHECK(limited.callbacks_delivered == 1);
  CHECK(limited.events_remaining == 1);
  CHECK(limited.budget_exhausted);
  CHECK(first_text == "first");

  // One delivery of one: nothing is left over, so the limit is not reported as
  // exhausted even though it was reached exactly.
  const auto drained = fixture.update({.max_callbacks = 1});
  CHECK(drained.callbacks_delivered == 1);
  CHECK(drained.events_remaining == 0);
  CHECK_FALSE(drained.budget_exhausted);
  CHECK(second_text == "second");
}

TEST_CASE("a callback limit ignores an entry no route can consume any more") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> second;
  bool disconnected = false;
  const auto first = fixture.add(
      410,
      {
          .callbacks =
              {
                  .on_text_delta =
                      [&](std::string_view) { disconnected = second->disconnect(); },
              },
      });
  second = fixture.add(
      411, {
               .callbacks =
                   {
                       .on_text_delta = [](std::string_view) { FAIL("delivered"); },
                   },
           });
  REQUIRE(fixture.push_delta(first->id(), "first"));
  REQUIRE(fixture.push_delta(second->id(), "second"));

  // The only delivery disconnects the other route, so the entry left pending is
  // dead rather than owed: reaching the limit exactly is not an exhausted budget.
  const auto stats = fixture.update({.max_callbacks = 1});
  CHECK(disconnected);
  CHECK(stats.callbacks_delivered == 1);
  CHECK(stats.events_remaining == 0);
  CHECK_FALSE(stats.budget_exhausted);
}

TEST_CASE("commit reseats history while a retained snapshot stays immutable") {
  PumpFixture fixture;
  fixture.conversation->messages->push_back(harnesscpp::Message{
      .role = harnesscpp::Role::assistant,
      .content = {harnesscpp::TextBlock{.text = "committed"}},
  });
  const auto snapshot = fixture.conversation->messages;
  const auto* original_block = snapshot.get();
  const auto route = fixture.add(406);
  static_cast<void>(fixture.push_and_update(completion_event(route->id())));

  REQUIRE(snapshot->size() == 1);
  CHECK(snapshot.get() == original_block);
  CHECK(fixture.conversation->messages.get() != original_block);
  REQUIRE(fixture.conversation->messages->size() == 3);
  CHECK(std::get<harnesscpp::TextBlock>(snapshot->front().content.front()).text ==
        "committed");
}

TEST_CASE("pump releases events without routes and events after terminal state") {
  PumpFixture fixture;
  const auto missing = harnesscpp::TurnId{.value = 214};
  CHECK(fixture
            .push_and_update(harnesscpp::detail::TextDeltaEvent{.turn_id = missing,
                                                                .text = "orphan"},
                             16)
            .events_remaining == 0);
  REQUIRE(fixture.push_delta(missing, std::string(16, 'x'), 16));
  bool completed = false;
  bool text_called = false;
  const auto route = fixture.add(
      215,
      {
          .callbacks = {
              .on_text_delta = [&text_called](std::string_view) { text_called = true; },
              .on_finished =
                  [&completed](harnesscpp::Result<harnesscpp::Completion> done) {
                    completed = done.has_value();
                  },
          },
      });
  REQUIRE(fixture.push(completion_event(route->id())));
  REQUIRE(fixture.push_delta(route->id(), "late"));
  CHECK(fixture.update().callbacks_delivered == 1);
  CHECK(completed);
  CHECK_FALSE(text_called);
  CHECK(route->terminal());
  CHECK(fixture.pump.live_route_count() == 0);
  CHECK(fixture.pump.find_route(route->id()));
  CHECK_FALSE(fixture.pump.find_route(harnesscpp::TurnId{.value = 999}));
}

TEST_CASE("pump discards detached unclaimed events and cleans terminal routes") {
  PumpFixture fixture;
  const auto live = fixture.add(216);
  live->detach();
  CHECK(fixture
            .push_and_update(harnesscpp::detail::TextDeltaEvent{.turn_id = live->id(),
                                                                .text = "unclaimed"})
            .events_remaining == 0);
  CHECK(fixture.pump.find_route(live->id()));

  const auto terminal = fixture.add(217);
  terminal->detach();
  CHECK(fixture.push_and_update(completion_event(terminal->id())).events_remaining ==
        0);
  CHECK_FALSE(fixture.pump.find_route(terminal->id()));
}

TEST_CASE("detached callback routes remain until pending delivery completes") {
  PumpFixture fixture;
  bool completed = false;
  const auto route = fixture.add(
      218,
      {
          .callbacks =
              {
                  .on_finished =
                      [&completed](harnesscpp::Result<harnesscpp::Completion> done) {
                        completed = done.has_value();
                      },
              },
      });
  route->detach();
  const auto deferred = fixture.push_and_update(completion_event(route->id()), 1024,
                                                {.max_callbacks = 0});
  CHECK(deferred.events_remaining == 1);
  CHECK(deferred.budget_exhausted);
  CHECK(fixture.pump.find_route(route->id()));

  CHECK(fixture.update().callbacks_delivered == 1);
  CHECK(completed);
  CHECK_FALSE(fixture.pump.find_route(route->id()));
}

TEST_CASE("events no callback can consume are released on arrival") {
  PumpFixture fixture;
  constexpr std::size_t limit = 32;
  const auto route = fixture.add(219);
  REQUIRE(fixture.push_delta(route->id(), "buffered", limit));
  const auto stats = fixture.push_and_update(
      harnesscpp::detail::ErrorEvent{
          .turn_id = route->id(),
          .error = {.category = harnesscpp::ErrorCategory::protocol,
                    .message = "failed"},
      },
      limit);
  CHECK(stats.callbacks_delivered == 0);
  CHECK(stats.events_remaining == 0);
  // The terminal still lands even with nothing observing it.
  CHECK(route->terminal());
  CHECK_FALSE(fixture.conversation->busy);
  // Both events returned their bytes, so the whole per-turn budget is free again.
  CHECK(fixture.push_delta(route->id(), std::string(limit, 'x'), limit));
}

TEST_CASE("a disconnected route keeps its turn but delivers nothing") {
  PumpFixture fixture;
  constexpr std::size_t limit = 64;
  std::string streamed;
  bool finished = false;
  const auto route = fixture.add(
      221, {
               .callbacks = {
                   .on_text_delta =
                       [&streamed](std::string_view delta) { streamed.append(delta); },
                   .on_finished =
                       [&finished](harnesscpp::Result<harnesscpp::Completion>) {
                         finished = true;
                       },
               },
           });
  REQUIRE(fixture.push_delta(route->id(), "streamed", limit));
  // Ingest both without delivering either, so the disconnect below lands on a
  // turn whose terminal outcome is queued but not yet reported.
  CHECK(fixture
            .push_and_update(completion_event(route->id()), limit, {.max_callbacks = 0})
            .events_remaining == 2);

  CHECK(route->disconnect());
  CHECK_FALSE(route->disconnect());

  const auto stats = fixture.update();
  CHECK(stats.callbacks_delivered == 0);
  // Both queued events were released rather than delivered, so the whole
  // per-turn budget is free again.
  CHECK(stats.events_remaining == 0);
  CHECK(streamed.empty());
  CHECK_FALSE(finished);
  // The turn itself ran to completion: history committed and busy cleared.
  REQUIRE(fixture.conversation->messages->size() == 2);
  CHECK(std::get<harnesscpp::TextBlock>(
            fixture.conversation->messages->back().content.front())
            .text == "done");
  CHECK_FALSE(fixture.conversation->busy);
  // With no delivery left to wait for, the turn is finished as soon as the
  // terminal event is processed.
  CHECK(route->finished());
  CHECK(fixture.push_delta(route->id(), std::string(limit, 'x'), limit));
}

TEST_CASE("a route that already reported its outcome cannot be disconnected") {
  PumpFixture fixture;
  bool finished = false;
  const auto route = fixture.add(
      222, {
               .callbacks =
                   {
                       .on_finished =
                           [&finished](harnesscpp::Result<harnesscpp::Completion>) {
                             finished = true;
                           },
                   },
           });
  CHECK(fixture.push_and_update(completion_event(route->id())).callbacks_delivered ==
        1);

  REQUIRE(finished);
  CHECK_FALSE(route->disconnect());
}

TEST_CASE("pump shutdown releases pending and queued event ownership") {
  PumpFixture fixture;
  const auto route =
      fixture.add(220, {
                           .callbacks =
                               {
                                   .on_text_delta = [](std::string_view) {},
                               },
                       });
  fixture.conversation->busy = true;
  CHECK(fixture
            .push_and_update(harnesscpp::detail::TextDeltaEvent{.turn_id = route->id(),
                                                                .text = "pending"},
                             1024, {.max_callbacks = 0})
            .events_remaining == 1);
  REQUIRE(fixture.push_delta(route->id(), "queued"));

  fixture.pump.shutdown();

  CHECK_FALSE(fixture.conversation->busy);
  CHECK_FALSE(fixture.pump.find_route(route->id()));
  CHECK(fixture.events->size() == 0);
  REQUIRE(fixture.push_delta(route->id(), std::string(1024, 'x')));
}

enum class DisconnectSite { text_delta, tool_call, finished };

TEST_CASE("disconnecting from inside a running callback preserves its frame") {
  const auto site = GENERATE(DisconnectSite::text_delta, DisconnectSite::tool_call,
                             DisconnectSite::finished);
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t observed_size = 0;
  std::size_t callback_calls = 0;
  bool disconnect_reported = site == DisconnectSite::finished;
  bool finished = false;
  auto disconnect_self = [&route, &observed_size, &callback_calls,
                          &disconnect_reported](const std::string& captured) {
    ++callback_calls;
    disconnect_reported = route->disconnect();
    // Reading a capture after the disconnect is the point: clearing the callbacks
    // eagerly would delete the closure this frame is running out of.
    observed_size = captured.size();
  };

  RouteOptions options{
      .tools = one_tool("forecast",
                        [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                          return schemacpp::Json{.text = R"({"ok":true})"};
                        }),
  };
  if (site == DisconnectSite::text_delta) {
    options.callbacks.on_text_delta =
        [disconnect_self, captured = std::string(64, 'x')](std::string_view) {
          disconnect_self(captured);
        };
    options.callbacks.on_finished =
        [&finished](harnesscpp::Result<harnesscpp::Completion>) { finished = true; };
  } else if (site == DisconnectSite::tool_call) {
    options.callbacks.on_tool_call = [disconnect_self, captured = std::string(64, 'y')](
                                         const harnesscpp::ToolCall&) {
      disconnect_self(captured);
    };
  } else {
    options.callbacks.on_finished =
        [disconnect_self, &finished,
         captured = std::string(64, 'z')](harnesscpp::Result<harnesscpp::Completion>) {
          finished = true;
          disconnect_self(captured);
        };
  }

  route = fixture.add(223, std::move(options));
  if (site == DisconnectSite::text_delta) {
    REQUIRE(fixture.push_delta(route->id(), "streamed"));
    static_cast<void>(fixture.push_and_update(completion_event(route->id())));
    CHECK(disconnect_reported);
    // The deferred clear still stops delivery at the very next event.
    CHECK_FALSE(finished);
    // The turn itself ran to completion: history committed and busy cleared.
    REQUIRE(fixture.conversation->messages->size() == 2);
    CHECK(std::get<harnesscpp::TextBlock>(
              fixture.conversation->messages->back().content.front())
              .text == "done");
    CHECK_FALSE(fixture.conversation->busy);
  } else if (site == DisconnectSite::tool_call) {
    CHECK(fixture.push_and_update(tool_event(route->id())).callbacks_delivered == 1);
    CHECK(disconnect_reported);
    // Tool dispatch belongs to the registry, so the result still reached the queue.
    REQUIRE(fixture.commands->try_pop());
  } else {
    CHECK(fixture.push_and_update(completion_event(route->id())).callbacks_delivered ==
          1);
    CHECK(finished);
    // The route is already finished here, so disconnect is a no-op.
    CHECK_FALSE(disconnect_reported);
  }
  CHECK(callback_calls == 1);
  CHECK(observed_size == 64);
}

TEST_CASE("disconnecting from inside a tool handler suppresses that call's observer") {
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t observer_calls = 0;
  bool disconnect_reported = false;
  route = fixture.add(
      226, {
               .tools = one_tool("forecast",
                                 [&route, &disconnect_reported](schemacpp::Json)
                                     -> harnesscpp::Result<schemacpp::Json> {
                                   disconnect_reported = route->disconnect();
                                   return schemacpp::Json{.text = R"({"ok":true})"};
                                 }),
               .callbacks =
                   {
                       .on_tool_call =
                           [&observer_calls](const harnesscpp::ToolCall&) {
                             ++observer_calls;
                           },
                   },
           });
  static_cast<void>(fixture.push_and_update(tool_event(route->id())));

  CHECK(disconnect_reported);
  // The handler ran inside this dispatch, so the deferred clear had not happened
  // yet when the observer was selected; the disconnect still has to suppress it.
  CHECK(observer_calls == 0);
  // Tool dispatch belongs to the registry, so the result still reached the queue.
  REQUIRE(fixture.commands->try_pop());
}

TEST_CASE("a finished route releases its callback captures while its handle stays "
          "attached") {
  PumpFixture fixture;
  auto captured = std::make_shared<int>(7);
  const std::weak_ptr<int> observed = captured;
  bool finished = false;
  const auto route =
      fixture.add(226, {
                           .callbacks =
                               {
                                   .on_finished =
                                       [&finished, held = std::move(captured)](
                                           harnesscpp::Result<harnesscpp::Completion>) {
                                         finished = *held == 7;
                                       },
                               },
                       });
  CHECK(fixture.push_and_update(completion_event(route->id())).callbacks_delivered ==
        1);
  CHECK(finished);

  // The handle is still attached, so the route keeps its identity and status,
  // but a finished turn has no further use for the host's captures.
  CHECK(fixture.pump.find_route(route->id()));
  CHECK(route->finished());
  CHECK(observed.expired());
}

TEST_CASE("a route with no on_finished still delivers a text delta queued before its "
          "terminal event") {
  PumpFixture fixture;
  auto captured = std::make_shared<int>(11);
  const std::weak_ptr<int> observed = captured;
  std::string streamed;
  const auto route =
      fixture.add(227, {
                           .callbacks =
                               {
                                   .on_text_delta =
                                       [&streamed, held = std::move(captured)](
                                           const std::string_view delta) {
                                         streamed.append(delta);
                                         CHECK(*held == 11);
                                       },
                               },
                       });
  REQUIRE(fixture.push_delta(route->id(), "streamed"));

  // The terminal lands with nothing observing it, so the route is finished
  // while the delta it queued earlier is still owed to the host.
  const auto terminal = fixture.push_and_update(completion_event(route->id()), 1024,
                                                {.max_callbacks = 0});
  CHECK(terminal.callbacks_delivered == 0);
  CHECK(route->finished());
  CHECK(streamed.empty());
  CHECK_FALSE(observed.expired());

  CHECK(fixture.update().callbacks_delivered == 1);
  CHECK(streamed == "streamed");
  CHECK(observed.expired());
}

TEST_CASE("terminal routes are cleaned even when every update is out of time") {
  const auto now = std::chrono::steady_clock::time_point{};
  PumpFixture fixture{[now] { return now; }};
  bool finished = false;
  const auto route = fixture.add(
      228, {
               .callbacks =
                   {
                       .on_finished =
                           [&finished](harnesscpp::Result<harnesscpp::Completion>) {
                             finished = true;
                           },
                   },
           });
  route->detach();
  REQUIRE(fixture.push(completion_event(route->id())));
  // A second queued event keeps ingestion from draining the queue, so the
  // deadline check after the first pop reports an exhausted budget.
  REQUIRE(fixture.push_delta(harnesscpp::TurnId{.value = 999}, "orphan"));

  const auto stats = fixture.update({.time_budget = std::chrono::microseconds{0}});

  CHECK(stats.budget_exhausted);
  CHECK(stats.callbacks_delivered == 1);
  CHECK(finished);
  // Cleanup is a single pass over the routes, so it runs even here.
  CHECK_FALSE(fixture.pump.find_route(route->id()));
}
