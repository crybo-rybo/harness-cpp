#include "runtime_test_support.hpp"

#include <array>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace std::chrono_literals;
using namespace harnesscpp::test_support;

TEST_CASE("event queue coalesces adjacent deltas") {
  harnesscpp::detail::EventQueue queue;
  const auto id = harnesscpp::TurnId{.value = 7};
  REQUIRE(
      queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = id, .text = "one"}, 32));
  REQUIRE(
      queue.push(harnesscpp::detail::TextDeltaEvent{.turn_id = id, .text = "two"}, 32));
  REQUIRE(queue.size() == 1);

  auto event = queue.try_pop();
  REQUIRE(event);
  CHECK(std::get<harnesscpp::detail::TextDeltaEvent>(*event).text == "onetwo");
  queue.release(*event);
}

TEST_CASE("a turn with empty callbacks still commits its history") {
  PumpFixture fixture;
  const auto route = fixture.add(9);

  const auto stats =
      fixture.push_and_update(completion_event(route->id(), {.text = "answer"}));
  CHECK(stats.callbacks_delivered == 0);
  // No callback can ever consume the completion, so the pump releases its bytes
  // on arrival rather than holding them for a registration that cannot happen.
  CHECK(stats.events_remaining == 0);
  CHECK(fixture.conversation->messages->size() == 2);
  CHECK_FALSE(fixture.conversation->busy);
  CHECK(route->terminal());
}

TEST_CASE("text deltas arrive in order and coalesce within each pump") {
  constexpr auto deltas = std::array<std::string_view, 4>{"one", "-", "two", "-three"};
  const auto split = GENERATE(std::size_t{0}, 1, 2, 3, 4);
  PumpFixture fixture;
  std::string received;
  std::size_t callback_count = 0;
  const auto route = fixture.add(
      100 + split,
      {
          .callbacks =
              {
                  .on_text_delta =
                      [&received, &callback_count](const std::string_view delta) {
                        received.append(delta);
                        ++callback_count;
                      },
              },
      });

  for (std::size_t index = 0; index < split; ++index) {
    REQUIRE(fixture.push_delta(route->id(), std::string{deltas[index]}));
  }
  static_cast<void>(fixture.update());
  for (std::size_t index = split; index < deltas.size(); ++index) {
    REQUIRE(fixture.push_delta(route->id(), std::string{deltas[index]}));
  }
  static_cast<void>(fixture.update());

  CHECK(received == "one-two-three");
  // Each pump coalesces everything the queue held for the turn into one call,
  // so only a pump that found deltas delivered any.
  const auto expected = static_cast<std::size_t>(split > 0) +
                        static_cast<std::size_t>(split < deltas.size());
  CHECK(callback_count == expected);
}

TEST_CASE("a turn that streams without pause does not hold back another turn") {
  PumpFixture fixture;
  std::string received;
  auto recording = [&received](const std::string& name) {
    return RouteOptions{
        .callbacks = {.on_text_delta = [&received, name](const std::string_view delta) {
          received += name + ":" + std::string{delta} + " ";
        }}};
  };
  const auto busy = fixture.add(15, recording("busy"));
  const auto quiet = fixture.add(16, recording("quiet"));
  constexpr harnesscpp::UpdateOptions one_callback{.max_callbacks = 1};

  REQUIRE(fixture.push_delta(busy->id(), "1"));
  REQUIRE(fixture.push_delta(quiet->id(), "1"));
  static_cast<void>(fixture.update(one_callback));
  REQUIRE(fixture.push_delta(busy->id(), "2"));
  static_cast<void>(fixture.update(one_callback));
  REQUIRE(fixture.push_delta(busy->id(), "3"));
  static_cast<void>(fixture.update(one_callback));

  CHECK(received == "busy:1 quiet:1 busy:23 ");
}

TEST_CASE("callback exceptions consume the event and leave the pump valid") {
  PumpFixture fixture;
  const auto route =
      fixture.add(10, {
                          .callbacks =
                              {
                                  .on_finished =
                                      [](harnesscpp::Result<harnesscpp::Completion>) {
                                        throw std::runtime_error{"app callback"};
                                      },
                              },
                      });
  REQUIRE(fixture.push(harnesscpp::detail::ErrorEvent{
      .turn_id = route->id(),
      .error = {.category = harnesscpp::ErrorCategory::network},
  }));

  CHECK_THROWS_AS(fixture.update(), std::runtime_error);
  CHECK(fixture.update().callbacks_delivered == 0);
}

TEST_CASE("pump budget is a soft deadline between callbacks") {
  auto now = std::chrono::steady_clock::time_point{};
  PumpFixture fixture{[&now] { return now; }};
  const auto first = fixture.add(
      11, {
              .callbacks =
                  {
                      .on_finished =
                          [&now](harnesscpp::Result<harnesscpp::Completion>) {
                            now += 2ms;
                          },
                  },
          });
  const auto second = fixture.add(
      12, {
              .callbacks =
                  {
                      .on_finished = [](harnesscpp::Result<harnesscpp::Completion>) {},
                  },
          });
  REQUIRE(fixture.push(completion_event(first->id(), {.text = "first"})));
  REQUIRE(fixture.push(completion_event(second->id(), {.text = "second"})));

  const auto stats = fixture.update({.time_budget = 1ms});
  CHECK(stats.callbacks_delivered == 1);
  CHECK(stats.events_remaining == 1);
  CHECK(stats.budget_exhausted);
  CHECK(fixture.update().callbacks_delivered == 1);
}

TEST_CASE("an already-expired positive budget still makes one unit of progress per "
          "call") {
  auto now = std::chrono::steady_clock::time_point{};
  PumpFixture fixture{[&now] {
    const auto sampled = now;
    now += std::chrono::hours{1};
    return sampled;
  }};
  std::size_t completed = 0;
  constexpr std::array turn_values{21U, 22U, 23U};
  for (const auto value : turn_values) {
    const auto route = fixture.add(
        value,
        {
            .callbacks =
                {
                    .on_finished =
                        [&completed](harnesscpp::Result<harnesscpp::Completion>) {
                          ++completed;
                        },
                },
        });
    REQUIRE(fixture.push(completion_event(route->id(), {.text = "done"})));
  }

  // The budget expires on the very first clock sample, yet each call still
  // ingests one event and delivers one callback.
  for (std::size_t remaining = 2; remaining > 0; --remaining) {
    const auto step = fixture.update({.time_budget = 1us});
    CHECK(step.callbacks_delivered == 1);
    CHECK(step.events_remaining == remaining);
    CHECK(step.budget_exhausted);
  }

  const auto third = fixture.update({.time_budget = 1us});
  CHECK(third.callbacks_delivered == 1);
  CHECK(third.events_remaining == 0);
  CHECK(completed == 3);
}

TEST_CASE("turn cancellation queues one command and stays safe without a worker") {
  const bool live_queue = GENERATE(true, false);
  PumpFixture fixture;
  const auto route = std::make_shared<harnesscpp::detail::TurnRoute>(
      harnesscpp::TurnId{.value = live_queue ? 14U : 221U},
      live_queue ? std::weak_ptr<harnesscpp::detail::CommandQueue>{fixture.commands}
                 : std::weak_ptr<harnesscpp::detail::CommandQueue>{},
      fixture.conversation,
      harnesscpp::detail::TurnRouteOptions{
          .max_tool_result_bytes = 1024,
      });

  CHECK(route->cancel());
  CHECK_FALSE(route->cancel());

  if (live_queue) {
    const auto command = fixture.commands->try_pop();
    REQUIRE(command);
    CHECK(std::get<harnesscpp::detail::CancelTurnCommand>(*command).turn_id ==
          route->id());
    CHECK_FALSE(fixture.commands->try_pop());
  }
}
