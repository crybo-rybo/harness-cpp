#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <format>
#include <harnesscpp/harnesscpp.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <vector>

// What one turn on Claude sends from request to request: the same prompt each time with
// something added at its end, and Claude's own reasoning back where it stood.
using namespace harnesscpp::test_support;

namespace {

struct Verdict {
  bool supported;
};

[[nodiscard]] std::string event(const std::string_view json) {
  return std::format("data: {}\n\n", json);
}

[[nodiscard]] std::string message_start(const std::string_view usage) {
  return event(std::format(
      R"({{"type":"message_start","message":{{"type":"message","role":"assistant","content":[],"stop_reason":null,"usage":{}}}}})",
      usage));
}

[[nodiscard]] std::string block(const std::size_t index, const std::string_view content,
                                const std::vector<std::string_view>& deltas) {
  auto events = event(
      std::format(R"({{"type":"content_block_start","index":{},"content_block":{}}})",
                  index, content));
  for (const auto delta : deltas) {
    events += event(std::format(
        R"({{"type":"content_block_delta","index":{},"delta":{}}})", index, delta));
  }
  return events +
         event(std::format(R"({{"type":"content_block_stop","index":{}}})", index));
}

constexpr std::string_view open_thinking =
    R"({"type":"thinking","thinking":"","signature":""})";
constexpr std::string_view open_text = R"({"type":"text","text":""})";

[[nodiscard]] std::string message_end(const std::string_view stop_reason) {
  return event(std::format(
             R"({{"type":"message_delta","delta":{{"stop_reason":"{}"}},"usage":{{"output_tokens":5}}}})",
             stop_reason)) +
         event(R"({"type":"message_stop"})");
}

// An answer after some reasoning, as Claude streams it when it leaves the reasoning's
// text out.
[[nodiscard]] std::string answer_stream(const std::string_view usage,
                                        const std::string_view signature,
                                        const std::string_view answer) {
  return message_start(usage) +
         block(0, open_thinking,
               {R"({"type":"thinking_delta","thinking":""})",
                std::format(R"({{"type":"signature_delta","signature":"{}"}})",
                            signature)}) +
         block(1, open_text,
               {std::format(R"({{"type":"text_delta","text":{}}})",
                            schemacpp::escape_json_string(answer))}) +
         message_end("end_turn");
}

[[nodiscard]] std::string member(const std::string& body, const std::string_view name) {
  const auto root = schemacpp::JsonView::parse(body);
  REQUIRE(root);
  const auto value = root->find(name);
  return value ? std::string{value->source()} : std::string{};
}

} // namespace

TEST_CASE("Claude's requests extend each other and carry its reasoning until the turn "
          "commits") {
  // Two calls with reasoning before and between them, and a text block that stays
  // empty.
  const auto calls =
      message_start(
          R"({"input_tokens":3,"cache_creation_input_tokens":100,"cache_read_input_tokens":0,"output_tokens":1})") +
      block(0, open_thinking,
            {R"({"type":"thinking_delta","thinking":"Cheese?\n"})",
             R"({"type":"thinking_delta","thinking":"\"No\" \u00e9"})",
             R"({"type":"signature_delta","signature":"c2lnLTE/+w=="})"}) +
      block(1, open_text, {}) +
      block(2, R"({"type":"redacted_thinking","data":"cmVkYWN0ZWQ="})", {}) +
      block(3, open_text, {R"({"type":"text_delta","text":"Checking."})"}) +
      block(4, R"({"type":"tool_use","id":"toolu_1","name":"lookup","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"topic\":\"moon\"}"})"}) +
      block(5, open_thinking,
            {R"({"type":"signature_delta","signature":"c2lnLTI="})"}) +
      block(
          6, R"({"type":"tool_use","id":"toolu_2","name":"lookup","input":{}})",
          {R"({"type":"input_json_delta","partial_json":"{\"topic\":\"cheese\"}"})"}) +
      message_end("tool_use");
  // The first attempt fails while Claude is still thinking.
  const auto failed =
      message_start(R"({"input_tokens":3})") +
      event(std::format(
          R"({{"type":"content_block_start","index":0,"content_block":{}}})",
          open_thinking)) +
      event(
          R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Lost"}})") +
      event(
          R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})");

  auto config = test_config();
  config.prompt_caching = true;
  config.sampling.max_tokens = 256;
  config.retry.max_attempts = 2;
  config.max_tool_calls_per_turn = 2;
  auto fixture = make_harness_fixture(
      std::move(config),
      {scripted_response(failed), scripted_response(calls),
       scripted_response(answer_stream(
           R"({"input_tokens":2,"cache_creation_input_tokens":20,"cache_read_input_tokens":100})",
           "c2lnLTM=", R"({"supported":"maybe"})")),
       scripted_response(answer_stream(
           R"({"input_tokens":1,"cache_creation_input_tokens":10,"cache_read_input_tokens":120})",
           "c2lnLTQ=", R"({"supported":false})")),
       scripted_response(anthropic_text_stream("Anything else?"))});
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "lookup",
       .description = "Look a topic up",
       .input_schema = {.text = R"({"type":"object"})"}},
      static_handler(R"({"found":true})")));
  fixture.conversation.config().system_prompt = "Be exact.";

  const auto answered =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, "Is the moon cheese?"));
  static_cast<void>(
      unwrap(fixture.harness.send_and_wait(fixture.conversation, "Thanks.")));

  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 5);
  CHECK(requests[1].body == requests[0].body);

  // The round goes back whole. Only the block that held no text is gone.
  const std::string question =
      R"({"content":[{"text":"Is the moon cheese?","type":"text"}],"role":"user"})";
  const std::string round =
      R"({"content":[{"signature":"c2lnLTE/+w==","thinking":"Cheese?\n\"No\" é","type":"thinking"},)"
      R"({"data":"cmVkYWN0ZWQ=","type":"redacted_thinking"},{"text":"Checking.","type":"text"},)"
      R"({"id":"toolu_1","input":{"topic":"moon"},"name":"lookup","type":"tool_use"},)"
      R"({"signature":"c2lnLTI=","thinking":"","type":"thinking"},)"
      R"({"id":"toolu_2","input":{"topic":"cheese"},"name":"lookup","type":"tool_use"}],"role":"assistant"},)"
      R"({"content":[{"content":"{\"found\":true}","is_error":false,"tool_use_id":"toolu_1","type":"tool_result"},)"
      R"({"content":"{\"found\":true}","is_error":false,"tool_use_id":"toolu_2","type":"tool_result"}],"role":"user"})";
  CHECK(
      requests[2].body ==
      R"({"cache_control":{"type":"ephemeral"},"max_tokens":256,"messages":[)" +
          question + "," + round +
          R"(],"model":"test-model","output_config":{"format":{"schema":{"required":["supported"],"type":"object","properties":{"supported":{"type":"boolean"}},"additionalProperties":false},"type":"json_schema"}},)"
          R"("stream":true,"system":"Be exact.","tool_choice":{"type":"none"},"tools":[{"description":"Look a topic up","input_schema":{"type":"object"},"name":"lookup"}]})");

  // Every later request only adds to the messages. Claude compares what stands before
  // each thinking block, so nothing there may change while the turn runs.
  for (std::size_t index = 2; index < 4; ++index) {
    CAPTURE(index);
    const auto& previous = requests[index - 1].body;
    const auto& body = requests[index].body;
    auto prefix = member(previous, "messages");
    prefix.back() = ',';
    CHECK(member(body, "messages").starts_with(prefix));
    for (const std::string_view name : {"system", "tools", "output_config"}) {
      CHECK(member(body, name) == member(previous, name));
    }
  }
  CHECK(member(requests[1].body, "tool_choice").empty());
  CHECK(requests[3].body.contains(
      R"({"content":[{"signature":"c2lnLTM=","thinking":"","type":"thinking"},{"text":"{\"supported\":\"maybe\"}","type":"text"}],"role":"assistant"})"));

  // The commit holds none of it, so the next turn sends none.
  CHECK(fixture.conversation.message_count() == 6);
  CHECK_FALSE(unwrap(fixture.conversation.to_json()).text.contains("thinking"));
  CHECK_FALSE(requests[4].body.contains("thinking"));
  CHECK(member(requests[4].body, "messages")
            .starts_with("[" + question +
                         R"(,{"content":[{"text":"Checking.","type":"text"},)"));

  // Claude reports the cached input apart from input_tokens.
  const auto& usage = answered.completion.usage;
  CHECK(usage.input_tokens == 103 + 122 + 131);
  CHECK(usage.cached_input_tokens == 220);
  CHECK(usage.cache_write_input_tokens == 130);
  CHECK(usage.output_tokens == 15);
}

// Claude refuses reasoning when something before it changed. Arguments no request can
// carry go back as `{}`, so the reasoning after such a call must stay out.
TEST_CASE("reasoning after a call whose arguments were replaced is left out") {
  const auto signature = [](const std::string_view text) {
    return std::format(R"({{"type":"signature_delta","signature":"{}"}})", text);
  };
  const auto before = signature("before");
  const auto after = signature("after");
  const auto calls =
      message_start(R"({"input_tokens":3})") + block(0, open_thinking, {before}) +
      block(
          1, R"({"type":"tool_use","id":"toolu_1","name":"lookup","input":{}})",
          {R"({"type":"input_json_delta","partial_json":"{\"topic\":1,\"topic\":2}"})"}) +
      block(2, open_thinking, {after}) +
      block(3, R"({"type":"tool_use","id":"toolu_2","name":"lookup","input":{}})", {}) +
      message_end("tool_use");
  auto fixture = make_harness_fixture(
      test_config(),
      {scripted_response(calls), scripted_response(anthropic_text_stream("Done."))});
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "lookup", .input_schema = {.text = R"({"type":"object"})"}},
      static_handler("true")));

  static_cast<void>(unwrap(fixture.harness.send_and_wait(fixture.conversation, "Go.")));

  const auto requests = fixture.server.requests();
  REQUIRE(requests.size() == 2);
  CHECK_FALSE(requests[0].body.contains("cache_control"));
  CHECK(requests[1].body.contains(R"("signature":"before")"));
  CHECK_FALSE(requests[1].body.contains(R"("signature":"after")"));
  CHECK(requests[1].body.contains(R"("id":"toolu_2")"));
}

TEST_CASE("large temporary thinking near max_conversation_bytes does not roll back "
          "tool execution or completion") {
  const std::string long_thinking(140, 't');
  const auto tool_turn =
      message_start(R"({"input_tokens":5})") +
      block(
          0, open_thinking,
          {std::format(R"({{"type":"thinking_delta","thinking":"{}"}})", long_thinking),
           R"({"type":"signature_delta","signature":"c2lnLTE="})"}) +
      block(1, R"({"type":"tool_use","id":"toolu_1","name":"lookup","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"topic\":\"moon\"}"})"}) +
      message_end("tool_use");
  const auto second_call =
      message_start(R"({"input_tokens":5})") +
      block(0, open_text, {R"({"type":"text_delta","text":"Almost."})"}) +
      block(1, R"({"type":"tool_use","id":"toolu_2","name":"lookup","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"topic\":\"mars\"}"})"}) +
      message_end("tool_use");

  // User prompt (3) + call (28) + result (32) + final/dropped (~40) fits 180 bytes,
  // while call + thinking (148) + result would exceed 180 bytes if thinking stole
  // committed Conversation budget.
  SECTION("normal completion after tool execution") {
    auto config = test_config();
    config.limits.max_conversation_bytes = 180;
    auto fixture = make_harness_fixture(
        std::move(config),
        {scripted_response(tool_turn),
         scripted_response(anthropic_text_stream("Completed safely."))});
    int calls = 0;
    REQUIRE(fixture.harness.tools().add_dynamic(
        {.name = "lookup", .input_schema = {.text = R"({"type":"object"})"}},
        [&calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
          ++calls;
          return schemacpp::Json{.text = R"({"status":"side-effect-ok"})"};
        }));

    const auto done =
        unwrap(fixture.harness.send_and_wait(fixture.conversation, "Go."));
    CHECK(calls == 1);
    CHECK(done.text == "Completed safely.");
    CHECK(fixture.conversation.message_count() == 4);
  }

  SECTION("round-limit completion after tool execution") {
    auto config = test_config();
    config.limits.max_conversation_bytes = 180;
    config.max_tool_rounds = 1;
    config.tool_round_limit = harnesscpp::ToolRoundLimitPolicy::complete;
    auto fixture =
        make_harness_fixture(std::move(config), {scripted_response(tool_turn),
                                                 scripted_response(second_call)});
    int calls = 0;
    REQUIRE(fixture.harness.tools().add_dynamic(
        {.name = "lookup", .input_schema = {.text = R"({"type":"object"})"}},
        [&calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
          ++calls;
          return schemacpp::Json{.text = R"({"status":"side-effect-ok"})"};
        }));

    const auto done =
        unwrap(fixture.harness.send_and_wait(fixture.conversation, "Go."));
    CHECK(calls == 1);
    CHECK(done.finish_reason == harnesscpp::FinishReason::tool_round_limit);
    CHECK(done.text == "Almost.");
    CHECK(done.unexecuted_tool_calls.size() == 1);
    CHECK(fixture.conversation.message_count() == 4);
  }
}
