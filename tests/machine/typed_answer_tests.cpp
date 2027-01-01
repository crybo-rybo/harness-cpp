#include "machine_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
using namespace harnesscpp::detail::machine_test;

// Event replays for a turn sent with a response format: the machine asks for the format
// where the dialect can carry it, publishes a candidate for the host's verdict, and
// ends the turn only on an accepted one.
namespace {

[[nodiscard]] TurnMachine
make_typed_machine(const bool beside_tools = true,
                   const ToolLoopPolicy tools = tool_policy()) {
  return {turn_id, typed_request(beside_tools), retry_policy(), tools};
}

constexpr std::string_view candidate = R"({"z":1,"a":true})";
constexpr std::string_view canonical = R"({"a":true,"z":1})";

void publish_candidate(TurnMachine& machine) {
  const auto action =
      machine.on_model_completed(text_response(std::string{candidate}), at(1ms));
  CHECK(expect_action<PublishAnswer>(action).candidate.answer.text == canonical);
  CHECK(machine.phase() == MachinePhase::awaiting_answer);
}

[[nodiscard]] std::string_view only_text(const Message& message) {
  REQUIRE(message.content.size() == 1);
  return std::get<TextBlock>(message.content.front()).text;
}

// The error of a turn that ran out of rounds before an answer was accepted.
void check_out_of_rounds(const std::optional<MachineAction>& action) {
  const auto& error = expect_action<ErrorEvent>(action).error;
  CHECK(error.category == harnesscpp::ErrorCategory::max_tool_rounds);
  CHECK(error.message ==
        "model exceeded the configured tool-round limit without a valid answer");
}

} // namespace

TEST_CASE("an accepted answer is committed as canonical JSON text") {
  auto machine = make_typed_machine();
  begin(machine);
  CHECK_FALSE(machine.on_text_delta("{"));
  // Claude may write a sentence in a block of its own before the answer.
  auto response = final_response(std::string{candidate});
  response.content.insert(response.content.begin(), TextBlock{.text = "Here it is."});

  const auto published = machine.on_model_completed(std::move(response), at(1ms));
  const auto& event = expect_action<PublishAnswer>(published).candidate;
  CHECK(event.turn_id == turn_id);
  CHECK(event.answer.text == canonical);

  const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  REQUIRE(completion.structured);
  CHECK(completion.structured->text == canonical);
  CHECK(completion.answer_attempt_count == 1);
  CHECK(completion.tool_round_count == 0);
  CHECK(completion.provider_request_id == "final-request");
  REQUIRE(completion.transcript.size() == 2);
  CHECK(only_text(completion.transcript.back()) == canonical);
}

TEST_CASE("rejected answers are corrected in the request and absent from the commit") {
  auto machine = make_typed_machine();
  begin(machine);
  // The first reply is not JSON, so the host is not asked.
  const auto prose = machine.on_model_completed(text_response("Yes."), at(1ms));
  const auto& corrected = expect_action<IssueModelRequest>(prose).request;
  REQUIRE(corrected->messages.size() == 3);
  CHECK(corrected->messages[1].role == Role::assistant);
  CHECK(only_text(corrected->messages[1]) == "Yes.");
  CHECK(corrected->messages[2].role == Role::user);
  CHECK(only_text(corrected->messages[2])
            .starts_with("That answer was rejected: the reply is not one JSON object"));

  // A tool round between two rejections has to survive the commit.
  static_cast<void>(
      only_tool_call(machine.on_model_completed(tool_response(), at(2ms))));
  static_cast<void>(expect_action<IssueModelRequest>(
      machine.on_tool_result(tool_result("call-1", "{}"), at(3ms))));
  publish_candidate(machine);
  const auto rejected = machine.on_answer_verdict("$.a must be a string", at(4ms));
  const auto& messages = expect_action<IssueModelRequest>(rejected).request->messages;
  REQUIRE(messages.size() == 7);
  CHECK(only_text(messages.back()) ==
        "That answer was rejected: $.a must be a string\n\nReply with only the "
        "corrected JSON object, without any other text or a code fence. It must match "
        "this JSON Schema:\n" +
            std::string{answer_schema});

  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(5ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  CHECK(completion.answer_attempt_count == 3);
  CHECK(completion.tool_round_count == 3);
  CHECK(completion.tool_call_count == 1);
  // The question, the tool round and the accepted answer.
  REQUIRE(completion.transcript.size() == 4);
  CHECK(
      std::holds_alternative<ToolCallBlock>(completion.transcript[1].content.front()));
  CHECK(std::holds_alternative<ToolResultBlock>(
      completion.transcript[2].content.front()));
  CHECK(only_text(completion.transcript[3]) == canonical);
}

TEST_CASE("a format that cannot go beside tools is asked for after the tool rounds") {
  auto machine = make_typed_machine(false);
  const auto begun = machine.begin(at(0ms));
  const auto& first = *expect_action<IssueModelRequest>(begun).request;
  CHECK(first.tools);
  CHECK_FALSE(first.answer_format);

  static_cast<void>(
      only_tool_call(machine.on_model_completed(tool_response(), at(1ms))));
  const auto next = machine.on_tool_result(tool_result("call-1", "{}"), at(2ms));
  CHECK_FALSE(expect_action<IssueModelRequest>(next).request->answer_format);

  // The free-form reply is thrown away, even when it is JSON.
  const auto finished =
      machine.on_model_completed(text_response(std::string{candidate}), at(3ms));
  const auto& last = *expect_action<IssueModelRequest>(finished).request;
  CHECK(last.answer_format);
  CHECK_FALSE(last.tools);
  CHECK(last.messages.size() == 3);

  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(4ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  // The extra request is neither a round nor a failed attempt.
  CHECK(completion.tool_round_count == 1);
  CHECK(completion.answer_attempt_count == 1);
  CHECK(completion.attempt_count == 3);
  CHECK(completion.transcript.size() == 4);
}

TEST_CASE("without tools the first request carries the format in either dialect") {
  auto typed = typed_request(false);
  typed.tools.reset();
  TurnMachine machine{turn_id, std::move(typed), retry_policy(), tool_policy()};

  const auto begun = machine.begin(at(0ms));
  CHECK(expect_action<IssueModelRequest>(begun).request->answer_format);
}

TEST_CASE("a typed turn that spent its tool calls goes on to its answer") {
  auto tools = tool_policy();
  tools.max_tool_calls = 1;
  const auto after_the_last_call = [&](const bool beside_tools) {
    auto machine = make_typed_machine(beside_tools, tools);
    begin(machine);
    static_cast<void>(
        only_tool_call(machine.on_model_completed(tool_response(), at(1ms))));
    const auto next = machine.on_tool_result(tool_result("call-1", "{}"), at(2ms));
    return expect_action<IssueModelRequest>(next).request;
  };

  const auto together = after_the_last_call(true);
  CHECK(together->answer_format);
  CHECK(together->tools);
  CHECK(together->disable_tools);

  // A free-form reply would only be thrown away, so none is asked for.
  const auto separate = after_the_last_call(false);
  CHECK(separate->answer_format);
  CHECK_FALSE(separate->tools);
}

TEST_CASE("a typed turn without a valid answer fails at the round limit under either "
          "policy") {
  for (const auto policy : {harnesscpp::ToolRoundLimitPolicy::fail,
                            harnesscpp::ToolRoundLimitPolicy::complete}) {
    INFO("policy " << static_cast<int>(policy));
    auto tools = tool_policy();
    tools.max_rounds = 1;
    tools.limit_policy = policy;
    auto machine = make_typed_machine(true, tools);
    begin(machine);
    static_cast<void>(expect_action<IssueModelRequest>(
        machine.on_model_completed(text_response("Yes."), at(1ms))));

    SECTION("a second rejection") {
      publish_candidate(machine);
      check_out_of_rounds(machine.on_answer_verdict("no", at(2ms)));
    }
    SECTION("a tool call") {
      check_out_of_rounds(machine.on_model_completed(tool_response(), at(2ms)));
    }
    SECTION("an enforcement failure") {
      const auto failed = machine.on_model_completed(
          {.schema_enforcement_failed = true,
           .schema_enforcement_message = "required property missing"},
          at(2ms));
      check_out_of_rounds(failed);
      const auto& err = expect_action<ErrorEvent>(failed).error;
      CHECK(err.provider_detail == "anthropic:schema_enforcement_failed");
      CHECK(err.provider_message == "required property missing");
    }
    SECTION("an accepted answer still completes") {
      publish_candidate(machine);
      const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
      CHECK(expect_action<CompletionEvent>(accepted).structured);
    }
  }
}

TEST_CASE("an enforcement failure repeats the request unchanged") {
  auto machine = make_typed_machine();
  begin(machine);

  // Its tool call must not run.
  auto failed = tool_response({TextBlock{.text = "half"}, tool_call()});
  failed.schema_enforcement_failed = true;
  const auto repeated = machine.on_model_completed(std::move(failed), at(1ms));
  CHECK(expect_action<IssueModelRequest>(repeated).request->messages.size() == 1);

  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  CHECK(completion.answer_attempt_count == 2);
  CHECK(completion.tool_round_count == 1);
  CHECK(completion.tool_call_count == 0);
  CHECK(completion.usage.input_tokens == 2);
}

TEST_CASE("an empty reply does not end a typed turn") {
  SECTION("asked for its answer, the model is asked again") {
    auto machine = make_typed_machine();
    begin(machine);
    const auto repeated = machine.on_model_completed(text_response(""), at(1ms));
    // Providers refuse a message without content, so the reply must not be in it.
    CHECK(expect_action<IssueModelRequest>(repeated).request->messages.size() == 1);

    publish_candidate(machine);
    const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
    CHECK(expect_action<CompletionEvent>(accepted).answer_attempt_count == 2);
  }
  SECTION("in the tool rounds, it is dropped like any other reply") {
    auto machine = make_typed_machine(false);
    begin(machine);
    const auto asked = machine.on_model_completed(text_response(""), at(1ms));
    const auto& request = *expect_action<IssueModelRequest>(asked).request;
    CHECK(request.answer_format);
    CHECK(request.messages.size() == 1);

    publish_candidate(machine);
    const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
    CHECK(expect_action<CompletionEvent>(accepted).answer_attempt_count == 1);
  }
}

TEST_CASE("an enforcement failure in an untyped turn is a protocol error") {
  auto machine = make_machine();
  begin(machine);
  const auto failed = machine.on_model_completed(
      {.schema_enforcement_failed = true,
       .schema_enforcement_message = "strict tool input mismatch"},
      at(1ms));
  const auto& err = expect_action<ErrorEvent>(failed).error;
  CHECK(err.category == harnesscpp::ErrorCategory::protocol);
  CHECK(err.provider_detail == "anthropic:schema_enforcement_failed");
  CHECK(err.provider_message == "strict tool input mismatch");
}

TEST_CASE("an enforcement failure while answer is deferred does not count as an "
          "answer attempt") {
  auto machine = make_typed_machine(false);
  begin(machine);
  const auto repeated =
      machine.on_model_completed({.schema_enforcement_failed = true}, at(1ms));
  static_cast<void>(expect_action<IssueModelRequest>(repeated));

  static_cast<void>(expect_action<IssueModelRequest>(
      machine.on_model_completed(text_response("done"), at(2ms))));
  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(3ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  CHECK(completion.answer_attempt_count == 1);
  CHECK(completion.tool_round_count == 1);
}

TEST_CASE("a deferred answer transitions to the answer format at max_rounds") {
  auto tools = tool_policy();
  tools.max_rounds = 1;
  auto machine = make_typed_machine(false, tools);
  begin(machine);
  static_cast<void>(
      only_tool_call(machine.on_model_completed(tool_response(), at(1ms))));
  const auto next = machine.on_tool_result(tool_result("call-1", "{}"), at(2ms));
  const auto& request = *expect_action<IssueModelRequest>(next).request;
  CHECK(request.answer_format);
  CHECK_FALSE(request.tools);

  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(3ms));
  const auto& completion = expect_action<CompletionEvent>(accepted);
  REQUIRE(completion.structured);
  CHECK(completion.tool_round_count == 1);
  CHECK(completion.answer_attempt_count == 1);
}

TEST_CASE("a length-cut free-form reply while answer is deferred still asks for the "
          "answer") {
  auto machine = make_typed_machine(false);
  begin(machine);
  auto cut = text_response("partial prose");
  cut.finish_reason = FinishReason::length;
  const auto asked = machine.on_model_completed(std::move(cut), at(1ms));
  const auto& request = *expect_action<IssueModelRequest>(asked).request;
  CHECK(request.answer_format);
  CHECK_FALSE(request.tools);
}

TEST_CASE("tool calls returned when no tools are available fail with protocol") {
  SECTION("after offer_answer_format clears tools") {
    auto machine = make_typed_machine(false);
    begin(machine);
    static_cast<void>(expect_action<IssueModelRequest>(
        machine.on_model_completed(text_response("ready"), at(1ms))));
    const auto rejected = machine.on_model_completed(tool_response(), at(2ms));
    const auto& err = expect_action<ErrorEvent>(rejected).error;
    CHECK(err.category == harnesscpp::ErrorCategory::protocol);
    CHECK(err.message == "model returned tool calls when no tools were available");
  }
  SECTION("on a request with no tools") {
    auto no_tools = request();
    no_tools.tools.reset();
    TurnMachine machine{turn_id, std::move(no_tools), retry_policy(), tool_policy()};
    begin(machine);
    const auto rejected = machine.on_model_completed(tool_response(), at(1ms));
    const auto& err = expect_action<ErrorEvent>(rejected).error;
    CHECK(err.category == harnesscpp::ErrorCategory::protocol);
    CHECK(err.message == "model returned tool calls when no tools were available");
  }
  SECTION("on a request with disable_tools set without a call-limit backstop") {
    auto disabled = request();
    disabled.disable_tools = true;
    TurnMachine machine{turn_id, std::move(disabled), retry_policy(), tool_policy()};
    begin(machine);
    const auto rejected = machine.on_model_completed(tool_response(), at(1ms));
    const auto& err = expect_action<ErrorEvent>(rejected).error;
    CHECK(err.category == harnesscpp::ErrorCategory::protocol);
    CHECK(err.message == "model returned tool calls when no tools were available");
  }
}

TEST_CASE("a rejected answer and its correction must fit the exchange budget") {
  auto response = text_response("Yes.");
  response.thinking = {{.value = ThinkingText{.signature = "signature"}}};
  // The size of the correction is the machine's own, so an unlimited turn measures it.
  auto unlimited = make_typed_machine(true, tool_policy());
  begin(unlimited);
  const auto corrected = unlimited.on_model_completed(response, at(1ms));
  const auto& messages = expect_action<IssueModelRequest>(corrected).request->messages;
  REQUIRE(messages.size() == 3);
  const auto needed =
      message_payload_bytes(messages[1]) + message_payload_bytes(messages[2]);

  auto tools = tool_policy();
  tools.max_exchange_bytes = needed;
  auto fitting = make_typed_machine(true, tools);
  begin(fitting);
  static_cast<void>(
      expect_action<IssueModelRequest>(fitting.on_model_completed(response, at(1ms))));

  tools.max_exchange_bytes = needed - 1;
  auto machine = make_typed_machine(true, tools);
  begin(machine);
  const auto rejected = machine.on_model_completed(response, at(1ms));
  const auto& error = expect_action<ErrorEvent>(rejected).error;
  CHECK(error.category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(error.message ==
        "rejected answer exceeds the remaining Conversation byte limit");

  // Thinking on a rejected answer is still bounded independently by max_exchange_bytes.
  response.thinking = {{.value = ThinkingText{.thinking = std::string(needed + 1, 't'),
                                              .signature = "sig"}}};
  tools.max_exchange_bytes = needed;
  auto over_thinking = make_typed_machine(true, tools);
  begin(over_thinking);
  const auto too_much_thinking =
      over_thinking.on_model_completed(std::move(response), at(1ms));
  CHECK(expect_action<ErrorEvent>(too_much_thinking).error.category ==
        harnesscpp::ErrorCategory::resource_limit);
}

TEST_CASE("erased rejected answers refund their exchange bytes before commit") {
  // Fit one rejected answer + correction, with zero headroom left for the final
  // answer unless the erased pair is refunded when the final answer is accepted.
  auto probe = make_typed_machine();
  begin(probe);
  const auto& probe_messages =
      expect_action<IssueModelRequest>(
          probe.on_model_completed(text_response("Yes."), at(1ms)))
          .request->messages;
  const auto rejection_bytes = message_payload_bytes(probe_messages[1]) +
                               message_payload_bytes(probe_messages[2]);

  auto tools = tool_policy();
  tools.max_exchange_bytes = rejection_bytes;
  auto machine = make_typed_machine(true, tools);
  begin(machine);
  static_cast<void>(expect_action<IssueModelRequest>(
      machine.on_model_completed(text_response("Yes."), at(1ms))));
  publish_candidate(machine);
  const auto accepted = machine.on_answer_verdict(std::nullopt, at(2ms));
  REQUIRE(expect_action<CompletionEvent>(accepted).structured);
}
