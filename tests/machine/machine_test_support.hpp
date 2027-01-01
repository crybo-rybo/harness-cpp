#pragma once

#include "kernel/retry.hpp"
#include "machine/turn_machine.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <harnesscpp/error.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
using harnesscpp::ContentBlock;
using harnesscpp::FinishReason;
using harnesscpp::Message;
using harnesscpp::Role;
using harnesscpp::TextBlock;
using harnesscpp::ToolCallBlock;
using harnesscpp::ToolResultBlock;
using harnesscpp::Usage;
using namespace harnesscpp::detail;

namespace harnesscpp::detail::machine_test {

inline constexpr TurnId turn_id{42};

[[nodiscard]] inline MachineTimePoint at(const std::chrono::milliseconds elapsed) {
  return MachineTimePoint{elapsed};
}

[[nodiscard]] inline ModelRequest request() {
  return {
      .system_prompt = "Be concise.",
      .messages =
          {
              {
                  .role = Role::user,
                  .content = {TextBlock{.text = "Hello"}},
              },
          },
      .tools = std::make_shared<const std::vector<ToolDefinition>>(
          std::vector{ToolDefinition{.name = "lookup"}}),
  };
}

inline constexpr std::string_view answer_schema = R"({"type":"object"})";

// A turn sent with a response format and one tool. `beside_tools` is what the dialect
// says about carrying both in one request.
[[nodiscard]] inline ModelRequest typed_request(const bool beside_tools) {
  auto typed = request();
  typed.answer_format = std::make_shared<const AnswerFormat>(AnswerFormat{
      .name = "answer",
      .schema = schemacpp::Json{.text = std::string{answer_schema}},
      .beside_tools = beside_tools,
  });
  return typed;
}

[[nodiscard]] inline RetryPolicy retry_policy() {
  return {
      .max_attempts = 3,
      .initial_backoff = 100ms,
      .max_backoff = 2s,
      .max_elapsed = 10s,
      .jitter_ratio = 0.0,
  };
}

[[nodiscard]] inline ToolLoopPolicy tool_policy() {
  return {
      .max_rounds = 3,
      .max_argument_bytes = 1024,
  };
}

// A well-formed plain-text completion. Every committed message needs at least
// one non-empty block, so an empty ModelResponse is not a completion any
// machine will accept.
[[nodiscard]] inline ModelResponse text_response(std::string text = "answer") {
  return {
      .content = {TextBlock{.text = std::move(text)}},
      .finish_reason = FinishReason::completed,
  };
}

[[nodiscard]] inline ToolCallBlock tool_call(std::string id = "call-1",
                                             std::string name = "lookup",
                                             std::string arguments = R"({"x":1})") {
  return {
      .id = std::move(id),
      .name = std::move(name),
      .arguments = schemacpp::Json{.text = std::move(arguments)},
  };
}

[[nodiscard]] inline ModelResponse tool_response(std::vector<ContentBlock> content = {
                                                     tool_call()}) {
  return {
      .content = std::move(content),
      .finish_reason = FinishReason::tool_use,
      .usage = {.input_tokens = 2, .output_tokens = 3},
      .provider_request_id = "tool-request",
  };
}

[[nodiscard]] inline Error error(const ErrorCategory category,
                                 std::string message = "attempt failed") {
  return {
      .category = category,
      .retryable = is_retryable(category),
      .message = std::move(message),
      .provider_detail = "sanitized detail",
      .provider_request_id = "request-123",
  };
}

[[nodiscard]] inline ToolResultBlock tool_result(std::string id, std::string json,
                                                 const bool is_error = false) {
  return {
      .tool_call_id = std::move(id),
      .result = schemacpp::Json{.text = std::move(json)},
      .is_error = is_error,
  };
}

[[nodiscard]] inline ModelResponse
final_response(std::string text = "done", const std::uint64_t input_tokens = 7,
               const std::uint64_t output_tokens = 11) {
  return {
      .content = {TextBlock{.text = std::move(text)}},
      .finish_reason = FinishReason::completed,
      .usage = {.input_tokens = input_tokens, .output_tokens = output_tokens},
      .provider_request_id = "final-request",
  };
}

// Asserts that a transition produced an action of type `Target` (either a
// direct MachineAction alternative or an alternative nested inside WorkerEvent).
template <typename Target>
const Target& expect_action(const std::optional<MachineAction>& action) {
  REQUIRE(action);
  if constexpr (std::is_same_v<Target, IssueModelRequest> ||
                std::is_same_v<Target, ScheduleRetryWake> ||
                std::is_same_v<Target, PublishToolBatch> ||
                std::is_same_v<Target, PublishAnswer> ||
                std::is_same_v<Target, WorkerEvent>) {
    REQUIRE(std::holds_alternative<Target>(*action));
    return std::get<Target>(*action);
  } else {
    REQUIRE(std::holds_alternative<WorkerEvent>(*action));
    const auto& event = std::get<WorkerEvent>(*action);
    REQUIRE(std::holds_alternative<Target>(event));
    return std::get<Target>(event);
  }
}

[[nodiscard]] inline const ToolCallEvent&
only_tool_call(const std::optional<MachineAction>& action) {
  const auto& batch = expect_action<PublishToolBatch>(action);
  REQUIRE(batch.calls.size() == 1);
  return batch.calls.front();
}

[[nodiscard]] inline TurnMachine
make_machine(const RetryPolicy policy = retry_policy(),
             const ToolLoopPolicy tools = tool_policy()) {
  return {turn_id, request(), policy, tools};
}

inline void begin(TurnMachine& machine, const std::chrono::milliseconds elapsed = 0ms) {
  static_cast<void>(expect_action<IssueModelRequest>(machine.begin(at(elapsed))));
}

inline void enter_streaming(TurnMachine& machine) {
  begin(machine);
  const auto delta = machine.on_text_delta("first");
  REQUIRE(delta);
  CHECK(delta->turn_id == turn_id);
}

inline void enter_retry_wait(TurnMachine& machine) {
  begin(machine);
  static_cast<void>(expect_action<ScheduleRetryWake>(
      machine.on_attempt_failed(error(ErrorCategory::network), at(0ms))));
}

inline void enter_awaiting_tool(TurnMachine& machine) {
  begin(machine);
  static_cast<void>(
      only_tool_call(machine.on_model_completed(tool_response(), at(0ms))));
}

// Replaces the machine, since only a typed turn waits for a verdict.
inline void enter_awaiting_answer(TurnMachine& machine) {
  machine = {turn_id, typed_request(true), retry_policy(), tool_policy()};
  begin(machine);
  static_cast<void>(expect_action<PublishAnswer>(
      machine.on_model_completed(text_response("{}"), at(0ms))));
}

[[nodiscard]] inline bool
is_terminal_action(const std::optional<MachineAction>& action) {
  if (!action || !std::holds_alternative<WorkerEvent>(*action)) {
    return false;
  }
  const auto& event = std::get<WorkerEvent>(*action);
  return std::holds_alternative<CompletionEvent>(event) ||
         std::holds_alternative<ErrorEvent>(event) ||
         std::holds_alternative<CancelledEvent>(event);
}

} // namespace harnesscpp::detail::machine_test
