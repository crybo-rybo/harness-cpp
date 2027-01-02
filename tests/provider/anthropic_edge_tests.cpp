#include "fixture_support.hpp"
#include "json_text.hpp"
#include "providers/provider.hpp"
#include "providers/shared.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <harnesscpp/config.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
namespace {
using namespace harnesscpp;
using namespace harnesscpp::detail;
using namespace harnesscpp::test_fixtures;
[[nodiscard]] ProviderDecodeState text_state(const ProviderAdapter& adapter) {
  ProviderDecodeState state;
  start_anthropic_message(adapter, state);
  auto result = decode(
      adapter, "content_block_start",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})",
      state);
  REQUIRE(result);
  return state;
}
[[nodiscard]] ProviderDecodeState tool_state(const ProviderAdapter& adapter) {
  ProviderDecodeState state;
  start_anthropic_message(adapter, state);
  auto result = decode(
      adapter, "content_block_start",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tool_1","name":"lookup","input":{}}})",
      state);
  REQUIRE(result);
  return state;
}
constexpr std::string_view thinking_start =
    R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})";
constexpr std::string_view redacted_start =
    R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":"x"}})";
[[nodiscard]] ProviderDecodeState started_state(const ProviderAdapter& adapter,
                                                const std::string_view start) {
  ProviderDecodeState state;
  start_anthropic_message(adapter, state);
  REQUIRE(decode(adapter, "content_block_start", start, state));
  return state;
}
} // namespace
TEST_CASE("provider error tokens remain bounded and safe") {
  CHECK_FALSE(sanitize_error_token(""));
  CHECK_FALSE(sanitize_error_token(std::string(97, 'a')));
  CHECK(sanitize_error_token("Safe_123") == "Safe_123");
  CHECK_FALSE(sanitize_error_token("unsafe-value"));
}
TEST_CASE("Anthropic content decoding covers text, tool, and rejection shapes") {
  const auto adapter = anthropic_adapter();
  auto text = anthropic_content_via_stream(*adapter,
                                           R"({"type":"text","text":"answer"})", false);
  REQUIRE(text);
  REQUIRE(*text);
  CHECK(std::get<TextBlock>(**text).text == "answer");
  constexpr std::array invalid{
      "{}",
      "{\"type\":1}",
      "{\"type\":\"future\"}",
      "{\"type\":\"text\"}",
      "{\"type\":\"text\",\"text\":1}",
      "{\"type\":\"tool_use\",\"name\":\"lookup\",\"input\":{}}",
      "{\"type\":\"tool_use\",\"id\":\"id\",\"input\":{}}",
  };
  for (const auto json : invalid) {
    const auto result = anthropic_content_via_stream(*adapter, json, false);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::protocol);
  }
}
TEST_CASE("Anthropic requires an object at the tool input path in both start events") {
  const auto adapter = anthropic_adapter();
  for (const bool streaming : {false, true}) {
    const auto path =
        streaming ? "$.content_block.input" : "$.message.content[0].input";
    for (const std::string_view member :
         {"", R"(,"input":[])", R"(,"input":null)", R"(,"input":1)", R"(,"input":true)",
          R"(,"input":"private-value")"}) {
      CAPTURE(streaming, member);
      std::string block = R"({"type":"tool_use","id":"id","name":"lookup")";
      block.append(member).append("}");
      const auto result = anthropic_content_via_stream(*adapter, block, streaming);
      REQUIRE_FALSE(result);
      CHECK(result.error().category == ErrorCategory::protocol);
      CHECK(result.error().message.contains(path));
      CHECK(result.error().message.contains(member.empty() ? "is a required member"
                                                           : "must be an object"));
      CHECK_FALSE(result.error().message.contains("private-value"));
    }
  }
}
TEST_CASE("Anthropic finish and usage decoding covers every wire variant") {
  const auto adapter = anthropic_adapter();
  const auto finish_for = [&adapter](const std::string_view stop_reason_json) {
    ProviderDecodeState state;
    start_anthropic_message(*adapter, state);
    const auto body =
        std::string{R"({"type":"message_delta","delta":{"stop_reason":)"} +
        std::string{stop_reason_json} + "}}";
    REQUIRE(decode(*adapter, "message_delta", body, state));
    return state.response.finish_reason;
  };
  CHECK(finish_for("null") == FinishReason::unknown);
  for (const auto reason : {R"("end_turn")", R"("stop_sequence")"}) {
    CHECK(finish_for(reason) == FinishReason::completed);
  }
  CHECK(finish_for(R"("max_tokens")") == FinishReason::length);
  CHECK(finish_for(R"("tool_use")") == FinishReason::tool_use);
  CHECK(finish_for(R"("future")") == FinishReason::unknown);
  // Usage arrives on message_delta; each case is one such event whose root is the
  // usage owner, applied to a message that started with 1 input and 2 output.
  const auto apply_usage = [&adapter](const std::string_view owner, Usage& usage) {
    ProviderDecodeState state;
    start_anthropic_message(*adapter, state);
    state.response.usage = usage;
    auto body = std::string{owner};
    body.insert(1, R"("type":"message_delta","delta":{"stop_reason":null})" +
                       std::string{owner.size() > 2 ? "," : ""});
    const auto result = decode(*adapter, "message_delta", body, state);
    usage = state.response.usage;
    return result.has_value();
  };
  Usage usage{.input_tokens = 1, .output_tokens = 2};
  REQUIRE(apply_usage("{}", usage));
  CHECK(usage.input_tokens == 1);
  CHECK(usage.output_tokens == 2);
  REQUIRE_FALSE(apply_usage(R"({"usage":[]})", usage));
  REQUIRE(apply_usage(R"({"usage":{"input_tokens":7,"output_tokens":9}})", usage));
  CHECK(usage.input_tokens == 7);
  REQUIRE(apply_usage(R"({"usage":{"input_tokens":null}})", usage));
  CHECK(usage.input_tokens == 7);
  REQUIRE_FALSE(apply_usage(R"({"usage":{"input_tokens":"7"}})", usage));
  REQUIRE_FALSE(apply_usage(R"({"usage":{"output_tokens":"9"}})", usage));
}
TEST_CASE("Anthropic input usage adds up the three counts Claude reports") {
  const auto adapter = anthropic_adapter();
  ProviderDecodeState state;
  REQUIRE(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","content":[],"stop_reason":null,"usage":{"input_tokens":5,"cache_read_input_tokens":1000,"cache_creation_input_tokens":200,"output_tokens":1}}})",
      state));
  const auto& usage = state.response.usage;
  CHECK(usage.input_tokens == 1205);
  CHECK(usage.cached_input_tokens == 1000);
  CHECK(usage.cache_write_input_tokens == 200);
  // The counts are cumulative, and one that is missing or null has not changed.
  REQUIRE(decode(
      *adapter, "message_delta",
      R"({"type":"message_delta","delta":{"stop_reason":null},"usage":{"input_tokens":7,"cache_read_input_tokens":null,"output_tokens":9}})",
      state));
  CHECK(usage.input_tokens == 1207);
  CHECK(usage.cached_input_tokens == 1000);
  CHECK(usage.cache_write_input_tokens == 200);
  CHECK(usage.output_tokens == 9);
  for (const std::string_view member :
       {"cache_read_input_tokens", "cache_creation_input_tokens"}) {
    CAPTURE(member);
    require_protocol(
        decode(*adapter, "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":null},"usage":{")" +
                   std::string{member} + R"(":18446744073709551615}})",
               state));
  }
}
TEST_CASE("Anthropic reports output that could not match a schema, also mid-block") {
  const auto adapter = anthropic_adapter();
  constexpr std::string_view stopped =
      R"({"type":"message_delta","delta":{"stop_reason":"schema_enforcement_failed"}})";
  // The strict call may be left out, or its block may still be open.
  ProviderDecodeState absent;
  start_anthropic_message(*adapter, absent);
  auto open = tool_state(*adapter);
  for (auto* state : {&absent, &open}) {
    REQUIRE(decode(*adapter, "message_delta", stopped, *state));
    CHECK(state->response.schema_enforcement_failed);
    CHECK(state->response.schema_enforcement_message.empty());
    CHECK(decode(*adapter, "message_stop", R"({"type":"message_stop"})", *state));
    CHECK(state->completed);
  }

  ProviderDecodeState explained;
  start_anthropic_message(*adapter, explained);
  REQUIRE(decode(
      *adapter, "message_delta",
      R"({"type":"message_delta","delta":{"stop_reason":"schema_enforcement_failed",)"
      R"("stop_details":{"explanation":"output violated required property"}}})",
      explained));
  CHECK(explained.response.schema_enforcement_failed);
  CHECK(explained.response.schema_enforcement_message ==
        "output violated required property");
  CHECK(decode(*adapter, "message_stop", R"({"type":"message_stop"})", explained));
  CHECK(explained.completed);
}
TEST_CASE("Anthropic endpoint normalization appends the Messages path once") {
  const auto adapter = anthropic_adapter();
  constexpr std::array cases{
      std::pair{"https://api.anthropic.test", "https://api.anthropic.test/v1/messages"},
      std::pair{"https://api.anthropic.test/v1/messages///",
                "https://api.anthropic.test/v1/messages"},
  };
  const ModelRequest request{
      .messages = {Message{.role = Role::user, .content = {TextBlock{.text = "hi"}}}},
      .sampling = SamplingConfig{.max_tokens = 32},
  };
  for (const auto& [base, expected] : cases) {
    INFO(base);
    auto config = anthropic_config();
    config.base_url = base;
    const auto encoded = adapter->make_request(config, request);
    REQUIRE(encoded);
    CHECK(encoded->url == expected);
  }
}
TEST_CASE("Anthropic stream start handles initial content and rejects bad envelopes") {
  const auto adapter = anthropic_adapter();
  ProviderDecodeState state;
  state.response.provider_request_id = "header-id";
  auto result = decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","request_id":"body-id","content":[{"type":"text","text":"initial"},{"type":"tool_use","id":"id","name":"lookup","input":{}}],"stop_reason":null,"usage":{"input_tokens":2}}})",
      state);
  REQUIRE(result);
  REQUIRE(result->size() == 1);
  CHECK(std::get<ProviderTextDelta>(result->front()).text == "initial");
  CHECK(state.response.provider_request_id == "header-id");
  // Without a header, the body's request id is used; one of the wrong kind is
  // a diagnostic read as absent, and does not fail the event.
  ProviderDecodeState from_body;
  REQUIRE(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","request_id":"body-id","content":[],"stop_reason":null,"usage":{}}})",
      from_body));
  CHECK(from_body.response.provider_request_id == "body-id");
  ProviderDecodeState malformed_id;
  REQUIRE(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","request_id":["x"],"content":[],"stop_reason":null,"usage":{}}})",
      malformed_id));
  CHECK(malformed_id.response.provider_request_id.empty());
  ProviderDecodeState immediate_refusal;
  REQUIRE(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","content":[],"stop_reason":"refusal","stop_details":{"category":"cyber","explanation":"Declined immediately."},"usage":{}}})",
      immediate_refusal));
  REQUIRE(immediate_refusal.response.refusal);
  CHECK(immediate_refusal.response.refusal->detail == "anthropic:cyber");
  CHECK(immediate_refusal.response.refusal->message == "Declined immediately.");
  require_protocol(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","content":[]}})", state));
  constexpr std::array invalid{
      R"({"type":"message_start"})",
      R"({"type":"message_start","message":[]})",
      R"({"type":"message_start","message":{"content":[]}})",
      R"({"type":"message_start","message":{"type":"future","content":[]}})",
      R"({"type":"message_start","message":{"type":"message","usage":[],"content":[]}})",
      R"({"type":"message_start","message":{"type":"message","stop_reason":7,"content":[]}})",
      R"({"type":"message_start","message":{"type":"message"}})",
      R"({"type":"message_start","message":{"type":"message","content":{}}})",
  };
  for (const auto body : invalid) {
    ProviderDecodeState fresh;
    require_protocol(decode(*adapter, "message_start", body, fresh));
  }
}
TEST_CASE("Anthropic stream content start rejects invalid lifecycle and shapes") {
  const auto adapter = anthropic_adapter();
  ProviderDecodeState empty;
  require_protocol(decode(
      *adapter, "content_block_start",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})",
      empty));
  constexpr std::array invalid{
      R"({"type":"content_block_start","content_block":{"type":"text","text":""}})",
      R"({"type":"content_block_start","index":"0","content_block":{"type":"text","text":""}})",
      R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})",
      R"({"type":"content_block_start","index":0})",
      R"({"type":"content_block_start","index":0,"content_block":[]})",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"future"}})",
  };
  for (const auto body : invalid) {
    ProviderDecodeState state;
    start_anthropic_message(*adapter, state);
    require_protocol(decode(*adapter, "content_block_start", body, state));
  }
  auto state = text_state(*adapter);
  require_protocol(decode(
      *adapter, "content_block_start",
      R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})",
      state));
}
TEST_CASE("Anthropic stream content deltas validate indexes, targets, and payloads") {
  const auto adapter = anthropic_adapter();
  constexpr std::array invalid_text{
      R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"x"}})",
      R"({"type":"content_block_delta","index":0})",
      R"({"type":"content_block_delta","index":0,"delta":[]})",
      R"({"type":"content_block_delta","index":0,"delta":{}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"future"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":7}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{}"}})",
  };
  for (const auto body : invalid_text) {
    auto state = text_state(*adapter);
    require_protocol(decode(*adapter, "content_block_delta", body, state));
  }
  auto text = text_state(*adapter);
  auto delta = decode(
      *adapter, "content_block_delta",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"x"}})",
      text);
  REQUIRE(delta);
  CHECK(std::get<ProviderTextDelta>(delta->front()).text == "x");
  auto tool = tool_state(*adapter);
  require_protocol(decode(
      *adapter, "content_block_delta",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"x"}})",
      tool));
  for (
      const auto body :
      {R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta"}})",
       R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":7}})"}) {
    tool = tool_state(*adapter);
    require_protocol(decode(*adapter, "content_block_delta", body, tool));
  }
}
TEST_CASE("Anthropic stream validates thinking blocks and shows the host none") {
  const auto adapter = anthropic_adapter();
  constexpr std::array invalid_start{
      R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking"}})",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":7}})",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking"}})",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":7}})",
  };
  for (const auto body : invalid_start) {
    ProviderDecodeState state;
    start_anthropic_message(*adapter, state);
    require_protocol(decode(*adapter, "content_block_start", body, state));
  }

  // Thinking produces no event, no response block, and no semantic output, so
  // a retry stays possible. Multiple signature_delta frames concatenate.
  auto thinking = started_state(*adapter, thinking_start);
  for (
      const auto body : {
          R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"hmm"}})",
          R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"sig-"}})",
          R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"part2"}})",
          R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":""}})",
      }) {
    const auto skipped = decode(*adapter, "content_block_delta", body, thinking);
    REQUIRE(skipped);
    CHECK(skipped->empty());
  }
  CHECK(thinking.response.content.empty());
  REQUIRE(thinking.response.thinking.size() == 1);
  CHECK(std::get<ThinkingText>(thinking.response.thinking.front().value).signature ==
        "sig-part2");

  constexpr std::array invalid_on_thinking{
      R"({"type":"content_block_delta","index":1,"delta":{"type":"thinking_delta","thinking":"x"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":7}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"x"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{}"}})",
  };
  for (const auto body : invalid_on_thinking) {
    auto state = started_state(*adapter, thinking_start);
    require_protocol(decode(*adapter, "content_block_delta", body, state));
  }
  constexpr std::array thinking_deltas{
      R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"x"}})",
      R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"x"}})",
  };
  for (const auto body : thinking_deltas) {
    auto redacted = started_state(*adapter, redacted_start);
    require_protocol(decode(*adapter, "content_block_delta", body, redacted));
    auto text = text_state(*adapter);
    require_protocol(decode(*adapter, "content_block_delta", body, text));
  }

  // A thinking block holds its index: its stop is accepted, and the next block
  // takes the index after it.
  REQUIRE(decode(*adapter, "content_block_stop",
                 R"({"type":"content_block_stop","index":0})", thinking));
  require_protocol(decode(
      *adapter, "content_block_start",
      R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})",
      thinking));
  REQUIRE(decode(
      *adapter, "content_block_start",
      R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})",
      thinking));
  REQUIRE(thinking.response.content.size() == 1);
  CHECK(std::holds_alternative<TextBlock>(thinking.response.content.front()));

  // Thinking inside message_start holds its index the same way.
  ProviderDecodeState initial;
  REQUIRE(decode(
      *adapter, "message_start",
      R"({"type":"message_start","message":{"type":"message","content":[{"type":"thinking","thinking":"hmm","signature":"sig"},{"type":"redacted_thinking","data":"x"},{"type":"text","text":"hi"}],"stop_reason":null}})",
      initial));
  REQUIRE(initial.response.content.size() == 1);
  CHECK(std::get<TextBlock>(initial.response.content.front()).text == "hi");
  REQUIRE(initial.response.thinking.size() == 2);
  CHECK(std::get<ThinkingText>(initial.response.thinking[0].value).signature == "sig");
  REQUIRE(decode(
      *adapter, "content_block_start",
      R"({"type":"content_block_start","index":3,"content_block":{"type":"text","text":""}})",
      initial));
}
TEST_CASE("Anthropic closes the last block only for a response that stopped early") {
  const auto adapter = anthropic_adapter();
  const auto finish = [&adapter](const std::string_view reason) {
    auto state = started_state(*adapter, thinking_start);
    const auto body =
        std::string{R"({"type":"message_delta","delta":{"stop_reason":")"} +
        std::string{reason} + R"("}})";
    if (!decode(*adapter, "message_delta", body, state)) {
      return false;
    }
    REQUIRE(decode(*adapter, "message_stop", R"({"type":"message_stop"})", state));
    return state.completed;
  };
  for (const auto reason : {"max_tokens", "model_context_window_exceeded", "refusal",
                            "schema_enforcement_failed"}) {
    CAPTURE(reason);
    CHECK(finish(reason));
  }
  // The turn would go on with these, so a missing content_block_stop is an error.
  for (const auto reason : {"end_turn", "stop_sequence", "tool_use"}) {
    CAPTURE(reason);
    CHECK_FALSE(finish(reason));
  }
}
TEST_CASE("Anthropic stream message finish enforces lifecycle and usage") {
  const auto adapter = anthropic_adapter();
  ProviderDecodeState empty;
  require_protocol(
      decode(*adapter, "message_delta",
             R"({"type":"message_delta","delta":{"stop_reason":"end_turn"}})", empty));
  require_protocol(
      decode(*adapter, "message_stop", R"({"type":"message_stop"})", empty));
  constexpr std::array invalid{
      R"({"type":"message_delta"})",
      R"({"type":"message_delta","delta":[]})",
      R"({"type":"message_delta","delta":{"stop_reason":7}})",
  };
  for (const auto body : invalid) {
    ProviderDecodeState state;
    start_anthropic_message(*adapter, state);
    require_protocol(decode(*adapter, "message_delta", body, state));
  }
  ProviderDecodeState state;
  start_anthropic_message(*adapter, state);
  REQUIRE(decode(*adapter, "message_delta",
                 R"({"type":"message_delta","delta":{"stop_reason":null}})", state));
  require_protocol(
      decode(*adapter, "message_stop", R"({"type":"message_stop"})", state));
  state = ProviderDecodeState{};
  start_anthropic_message(*adapter, state);
  REQUIRE(decode(
      *adapter, "message_delta",
      R"({"type":"message_delta","delta":{"stop_reason":"max_tokens"},"usage":{"output_tokens":3}})",
      state));
  REQUIRE(decode(*adapter, "message_stop", R"({"type":"message_stop"})", state));
  CHECK(state.response.finish_reason == FinishReason::length);
  CHECK(state.response.usage.output_tokens == 3);
}
TEST_CASE("Anthropic stream envelopes and provider errors cover safe categories") {
  const auto adapter = anthropic_adapter();
  ProviderDecodeState state;
  require_protocol(decode(*adapter, "ping", R"({})", state));
  require_protocol(decode(*adapter, "ping", R"({"type":"message_stop"})", state));
  constexpr std::array cases{
      std::pair{"authentication_error", ErrorCategory::authentication},
      std::pair{"permission_error", ErrorCategory::authentication},
      std::pair{"rate_limit_error", ErrorCategory::rate_limit},
      std::pair{"overloaded_error", ErrorCategory::network},
      std::pair{"api_error", ErrorCategory::network},
      std::pair{"other_error", ErrorCategory::protocol},
  };
  for (const auto& [type, category] : cases) {
    const auto body = std::string{R"({"type":"error","error":{"type":")"} + type +
                      R"(","message":"private"},"request_id":"id"})";
    auto result = decode(*adapter, "error", body, state);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == category);
    CHECK(result.error().provider_detail == std::string{"anthropic:"} + type);
    CHECK(result.error().provider_message == "private");
    CHECK(result.error().message == "Anthropic stream returned an error");
    CHECK(result.error().provider_request_id == "id");
    CHECK(result.error().retryable == (category == ErrorCategory::rate_limit ||
                                       category == ErrorCategory::network));
  }
  for (const auto body :
       {R"({"type":"error"})", R"({"type":"error","error":[]})",
        R"({"type":"error","error":{"type":7}})",
        R"({"type":"error","error":{"type":"unsafe-secret-value"}})"}) {
    auto result = decode(*adapter, "error", body, state);
    REQUIRE_FALSE(result);
    CHECK(result.error().provider_detail == "anthropic:unknown_error");
  }
  // Each identifier is read on its own: one of the wrong kind reads as absent
  // without hiding the other.
  auto bad_type =
      decode(*adapter, "error",
             R"({"type":"error","error":{"type":7},"request_id":"id"})", state);
  REQUIRE_FALSE(bad_type);
  CHECK(bad_type.error().provider_detail == "anthropic:unknown_error");
  CHECK(bad_type.error().provider_request_id == "id");
  auto bad_id = decode(
      *adapter, "error",
      R"({"type":"error","error":{"type":"overloaded_error"},"request_id":9})", state);
  REQUIRE_FALSE(bad_id);
  CHECK(bad_id.error().provider_detail == "anthropic:overloaded_error");
  CHECK(bad_id.error().provider_request_id.empty());

  const auto oversized_body =
      std::string{
          R"({"type":"error","error":{"type":"overloaded_error"},"request_id":")"} +
      std::string(20'000, 'a') + R"("})";
  auto oversized_err = decode(*adapter, "error", oversized_body, state);
  REQUIRE_FALSE(oversized_err);
  CHECK(oversized_err.error().provider_request_id.empty());

  auto control_err = decode(
      *adapter, "error",
      R"({"type":"error","error":{"type":"overloaded_error"},"request_id":"req-\u0001bad"})",
      state);
  REQUIRE_FALSE(control_err);
  CHECK(control_err.error().provider_request_id.empty());
}
