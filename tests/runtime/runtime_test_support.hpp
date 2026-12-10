#pragma once

#include "runtime/pump.hpp"
#include "runtime/tool_dispatch.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <scry/error.hpp>
#include <scry/events.hpp>
#include <scry/tool_registry.hpp>
#include <scrydantic/json.hpp>
#include <string>
#include <utility>
#include <variant>

namespace scry::test_support {

[[nodiscard]] inline scry::ToolDefinition tool_definition(std::string name) {
  return {
      .name = std::move(name),
      .description = "test tool",
      .input_schema = {.text = "{}"},
  };
}

[[nodiscard]] inline scry::detail::ToolRegistrationPtr
registered_dispatched_tool(std::string name,
                           scry::detail::DispatchedToolHandler handler) {
  return std::make_shared<const scry::detail::RegisteredTool>(
      scry::detail::RegisteredTool{
          .definition = tool_definition(std::move(name)),
          .handler = std::move(handler),
      });
}

// A snapshot assembled by hand stores the same adapted handler a registration
// would, so the two paths cannot drift.
[[nodiscard]] inline scry::detail::ToolRegistrationPtr
registered_tool(std::string name, scry::ContextualToolHandler handler) {
  return registered_dispatched_tool(std::move(name),
                                    scry::detail::adapt_handler(std::move(handler)));
}

[[nodiscard]] inline scry::detail::ToolRegistrationPtr
registered_tool(std::string name, scry::ToolHandler handler) {
  return registered_dispatched_tool(std::move(name),
                                    scry::detail::adapt_handler(std::move(handler)));
}

[[nodiscard]] inline scry::detail::FrozenToolEntries
frozen_tools(scry::detail::ToolSnapshot tools) {
  return std::make_shared<const scry::detail::ToolSnapshot>(std::move(tools));
}

[[nodiscard]] inline scry::detail::FrozenToolEntries
one_tool(std::string name, scry::ToolHandler handler) {
  return frozen_tools({registered_tool(std::move(name), std::move(handler))});
}

[[nodiscard]] inline scry::detail::FrozenToolEntries
one_tool(std::string name, scry::ContextualToolHandler handler) {
  return frozen_tools({registered_tool(std::move(name), std::move(handler))});
}

[[nodiscard]] inline scry::ToolCallBlock tool_call(std::string name = "forecast",
                                                   std::string id = "call-1") {
  return {
      .id = std::move(id),
      .name = std::move(name),
      .arguments = {.text = R"({"z":2,"a":1})"},
  };
}

[[nodiscard]] inline scry::detail::ToolCallEvent
tool_event(const scry::TurnId turn_id, std::string name = "forecast",
           std::string id = "call-1",
           const std::size_t remaining = std::numeric_limits<std::size_t>::max()) {
  return {
      .turn_id = turn_id,
      .call = tool_call(std::move(name), std::move(id)),
      .remaining_exchange_bytes = remaining,
  };
}

// A call to a typed turn's response tool, as the machine publishes it.
[[nodiscard]] inline scry::detail::ToolCallEvent
answer_event(const scry::TurnId turn_id,
             const scry::detail::ToolCallRole role = scry::detail::ToolCallRole::answer,
             std::string id = "answer-1",
             std::string arguments = R"({"supported":true})") {
  return {
      .turn_id = turn_id,
      .call = {.id = std::move(id),
               .name = "respond",
               .arguments = {.text = std::move(arguments)}},
      .round = 1,
      .role = role,
  };
}

// The parts of a completion that suites vary: the assistant text and the retry
// bookkeeping.
struct CompletionOptions {
  std::string text{"done"};
  std::uint32_t attempt_count{1};
  std::string provider_request_id{"request-id"};
};

// The transcript a completion carries is the turn's whole message list, so it
// opens with the user message the turn was sent with.
[[nodiscard]] inline scry::detail::CompletionEvent
completion_event(const scry::TurnId turn_id, CompletionOptions options = {}) {
  return {
      .turn_id = turn_id,
      .transcript =
          {
              scry::Message{
                  .role = scry::Role::user,
                  .content = {scry::TextBlock{.text = "question"}},
              },
              scry::Message{
                  .role = scry::Role::assistant,
                  .content = {scry::TextBlock{.text = std::move(options.text)}},
              },
          },
      .finish_reason = scry::FinishReason::completed,
      .attempt_count = options.attempt_count,
      .provider_request_id = std::move(options.provider_request_id),
  };
}

// Everything a test wants to vary about a route, shared by the tool-dispatch and
// pump-delivery suites.
struct RouteOptions {
  // A real turn always freezes a snapshot, even of an empty registry.
  scry::detail::FrozenToolEntries tools{frozen_tools({})};
  std::size_t max_tool_result_bytes{1024};
  std::optional<std::uint32_t> max_tool_calls{};
  scry::TurnCallbacks callbacks{};
  scry::AnswerValidator validate_answer{};
};

struct PumpFixture {
  PumpFixture() = default;
  explicit PumpFixture(scry::detail::PumpClock clock)
      : pump{events, std::move(clock)} {}

  std::shared_ptr<scry::detail::CommandQueue> commands{
      std::make_shared<scry::detail::CommandQueue>()};
  std::shared_ptr<scry::detail::EventQueue> events{
      std::make_shared<scry::detail::EventQueue>()};
  std::shared_ptr<scry::detail::ConversationState> conversation{
      std::make_shared<scry::detail::ConversationState>()};
  scry::detail::PumpState pump{events};

  // A route registered with the fixture's pump, as Harness::send registers one.
  [[nodiscard]] std::shared_ptr<scry::detail::TurnRoute>
  add(const std::uint64_t id, RouteOptions options = {}) {
    auto added = std::make_shared<scry::detail::TurnRoute>(
        scry::TurnId{.value = id}, std::make_shared<std::atomic<bool>>(false), commands,
        conversation,
        scry::detail::TurnRouteOptions{
            .tools = std::move(options.tools),
            .max_tool_result_bytes = options.max_tool_result_bytes,
            .max_tool_calls = options.max_tool_calls,
            .callbacks = std::move(options.callbacks),
            .validate_answer = std::move(options.validate_answer),
        });
    pump.add_route(added);
    return added;
  }

  [[nodiscard]] bool push(scry::detail::WorkerEvent event,
                          const std::size_t max_bytes = 1024) {
    return events->push(std::move(event), max_bytes);
  }

  [[nodiscard]] bool push_delta(const scry::TurnId turn_id, std::string text,
                                const std::size_t max_bytes = 1024) {
    return push(
        scry::detail::TextDeltaEvent{.turn_id = turn_id, .text = std::move(text)},
        max_bytes);
  }

  scry::UpdateStats update(const scry::UpdateOptions options = {}) {
    return pump.update(options);
  }

  scry::UpdateStats push_and_update(scry::detail::WorkerEvent event,
                                    const std::size_t max_bytes = 1024,
                                    const scry::UpdateOptions options = {}) {
    REQUIRE(push(std::move(event), max_bytes));
    return update(options);
  }
};

// The next command the pump posted, which has to be a tool result.
[[nodiscard]] inline scry::Result<scry::ToolResultBlock>
pop_tool_result(PumpFixture& fixture) {
  auto command = fixture.commands->try_pop();
  REQUIRE(command);
  auto* const posted = std::get_if<scry::detail::ToolResultCommand>(&*command);
  REQUIRE(posted);
  return std::move(posted->result);
}

} // namespace scry::test_support
