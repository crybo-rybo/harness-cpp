#include "support/harness_test_support.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <harnesscpp/harnesscpp.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What a host learns when the provider rejects a request, cuts a response short, or
// refuses it.
using namespace harnesscpp::test_support;
namespace frames = harnesscpp::testing::stream_frames;
using harnesscpp::ErrorCategory;
using harnesscpp::ProviderDialect;

namespace {

constexpr std::size_t maximum_message_bytes = 1024;

[[nodiscard]] harnesscpp::Config config_for(const ProviderDialect dialect) {
  auto config = test_config();
  config.dialect = dialect;
  return config;
}

struct Outcome {
  harnesscpp::Result<harnesscpp::Completion> result;
  std::string streamed;
  int handler_calls{};
  std::size_t committed_messages{};
  std::size_t requests_sent{};
};

// Runs one turn against scripted responses, with one tool registered under the name
// the scripted calls use.
[[nodiscard]] Outcome run_turn(harnesscpp::Config config,
                               std::vector<ScriptedResponse> responses) {
  auto fixture = make_harness_fixture(std::move(config), std::move(responses));
  int handler_calls = 0;
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "save",
       .description = "Saves a note",
       .input_schema = {.text = R"({"type":"object"})"}},
      [&handler_calls](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        ++handler_calls;
        return schemacpp::Json{.text = "{}"};
      }));
  std::string streamed;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> result;
  REQUIRE(fixture.harness.send(
      fixture.conversation, "Save a note",
      {.on_text_delta =
           [&streamed](const std::string_view text) { streamed.append(text); },
       .on_finished =
           [&result](harnesscpp::Result<harnesscpp::Completion> finished) {
             result = std::move(finished);
           }}));
  REQUIRE(pump_until(fixture.harness, [&result] { return result.has_value(); }));
  return {.result = std::move(*result),
          .streamed = std::move(streamed),
          .handler_calls = handler_calls,
          .committed_messages = fixture.conversation.message_count(),
          .requests_sent = fixture.server.requests().size()};
}

[[nodiscard]] Outcome run_turn(harnesscpp::Config config, ScriptedResponse response) {
  std::vector<ScriptedResponse> responses;
  responses.push_back(std::move(response));
  return run_turn(std::move(config), std::move(responses));
}

// Runs a turn that must fail and must leave nothing behind.
[[nodiscard]] harnesscpp::Error failed_turn(harnesscpp::Config config,
                                            ScriptedResponse response) {
  auto outcome = run_turn(std::move(config), std::move(response));
  REQUIRE_FALSE(outcome.result);
  CHECK(outcome.handler_calls == 0);
  CHECK(outcome.committed_messages == 0);
  return std::move(outcome.result.error());
}

[[nodiscard]] ScriptedResponse rejection(const int status, std::string body) {
  return {.status = status, .body_chunks = {std::move(body)}};
}

[[nodiscard]] std::string error_with_message(const std::string_view message) {
  return R"({"error":{"message":)" + schemacpp::escape_json_string(message) + "}}";
}

// An Anthropic response that streams `text` and then ends with this message_delta.
[[nodiscard]] std::string anthropic_text_then_delta(const std::string_view text,
                                                    const std::string_view delta) {
  return frames::anthropic_message_start("msg_test", {}, 2) +
         (text.empty() ? std::string{} : frames::anthropic_text_block(0, text)) +
         R"(data: {"type":"message_delta","delta":)" + std::string{delta} +
         "}\n\ndata: {\"type\":\"message_stop\"}\n\n";
}

[[nodiscard]] std::string openai_delta(const std::string_view delta) {
  return frames::openai_chunk_prefix("chatcmpl-test") + R"([{"index":0,"delta":)" +
         std::string{delta} + "}]}\n\n";
}

[[nodiscard]] std::string openai_end(const std::string_view finish_reason) {
  return frames::openai_stream_end(frames::openai_chunk_prefix("chatcmpl-test"),
                                   finish_reason, 4, 2);
}

} // namespace

TEST_CASE("a rejected request reports the provider's own explanation") {
  struct Case {
    ProviderDialect dialect;
    std::string_view body;
    std::string_view provider_message;
    std::string_view provider_detail;
  };
  constexpr std::array cases{
      Case{
          ProviderDialect::anthropic,
          R"({"type":"error","error":{"type":"not_found_error","message":"model: x"}})",
          "model: x", "anthropic:not_found_error"},
      Case{
          ProviderDialect::openai_compatible,
          R"({"error":{"message":"model \"x\" not found","type":"invalid_request_error"}})",
          "model \"x\" not found", "openai:invalid_request_error"},
      Case{ProviderDialect::openai_compatible, R"({"error":"model is loading"})",
           "model is loading", ""},
      Case{ProviderDialect::openai_compatible, R"({"message":"no route"})", "no route",
           ""},
      Case{ProviderDialect::openai_compatible, R"({"detail":"Not Found"})", "Not Found",
           ""},
      // What a wrong base_url reaches: a server that is not a model API.
      Case{ProviderDialect::openai_compatible, "404 page not found\n",
           "404 page not found", ""},
      Case{ProviderDialect::openai_compatible, "\n <html><body>Not Found</body></html>",
           "", ""},
      Case{ProviderDialect::openai_compatible, R"({"error":{"code":404}})", "", ""},
      Case{ProviderDialect::openai_compatible, "", "", ""},
  };
  for (const auto& test_case : cases) {
    CAPTURE(test_case.body);
    auto response = rejection(404, std::string{test_case.body});
    response.headers = {{.name = "request-id", .value = "req-rejected"}};

    const auto error = failed_turn(config_for(test_case.dialect), std::move(response));

    CHECK(error.category == ErrorCategory::protocol);
    CHECK(error.http_status == 404);
    CHECK(error.provider_request_id == "req-rejected");
    CHECK(error.provider_message == test_case.provider_message);
    // The provider's words stay in the one field documented to hold them.
    CHECK(error.message == "provider rejected the request");
    CHECK(error.provider_detail == test_case.provider_detail);
    CHECK(error.model_message.empty());
  }

  // A JSON error body larger than the 8 KiB retention cap arrives truncated; it must
  // not fall through to the plain-text branch and leak raw JSON framing.
  for (const std::string& oversized : {
           R"({"error":{"type":"invalid_request_error","message":")" +
               std::string(9000, 'a') + R"("}})",
           " [\n{\"error\":\"" + std::string(9000, 'a') + "\"}]",
       }) {
    const auto error = failed_turn(config_for(ProviderDialect::openai_compatible),
                                   rejection(400, oversized));
    CHECK(error.category == ErrorCategory::protocol);
    CHECK(error.provider_message.empty());
    CHECK(error.provider_detail.empty());
  }
}

TEST_CASE("an error inside the stream reports the provider's own explanation") {
  struct Case {
    ProviderDialect dialect;
    std::string_view stream;
  };
  constexpr std::array cases{
      Case{ProviderDialect::anthropic,
           "event: error\ndata: "
           R"({"type":"error","error":{"type":"api_error","message":"try later"}})"
           "\n\n"},
      Case{ProviderDialect::openai_compatible,
           "event: error\ndata: "
           R"({"error":{"type":"api_error","message":"try later"}})"
           "\n\n"},
      Case{ProviderDialect::openai_compatible, "data: {\"error\":\"try later\"}\n\n"},
  };
  for (const auto& test_case : cases) {
    CAPTURE(test_case.stream);
    const auto error =
        failed_turn(config_for(test_case.dialect), scripted_response(test_case.stream));
    CHECK(error.provider_message == "try later");
    CHECK_FALSE(error.message.contains("try later"));
    CHECK_FALSE(error.provider_detail.contains("try later"));
  }
}

TEST_CASE("the API key never leaves in the provider's words") {
  const auto key = test_config().api_key;
  auto config = config_for(ProviderDialect::openai_compatible);

  SECTION("every occurrence in an error body is replaced") {
    const auto error = failed_turn(
        config, rejection(401, error_with_message(key + " is not " + key + "!")));
    CHECK(error.provider_message == "[redacted] is not [redacted]!");
  }
  SECTION("a plain-text body is redacted too") {
    const auto error = failed_turn(config, rejection(400, "bad key " + key));
    CHECK(error.provider_message == "bad key [redacted]");
  }
  SECTION("a key that the length limit would split leaves no part of itself") {
    const std::string padding(maximum_message_bytes - 4, 'a');
    const auto error =
        failed_turn(config, rejection(400, error_with_message(padding + key)));
    CHECK(error.provider_message == padding + "[red");
  }
  SECTION("removing a control character does not put a key back together") {
    const auto split = key.substr(0, 5) + "\x1b" + key.substr(5);
    const auto error = failed_turn(config, rejection(400, error_with_message(split)));
    CHECK(error.provider_message == "[redacted]");
  }
  SECTION("a key configured with a trailing space is recognized without it") {
    config.api_key = key + " ";
    const auto error =
        failed_turn(config, rejection(401, error_with_message("bad key " + key)));
    CHECK(error.provider_message == "bad key [redacted]");
  }
  SECTION("a placeholder key does not garble ordinary words") {
    config.api_key = "x";
    const auto error = failed_turn(
        config,
        rejection(400, error_with_message("max_tokens context text; bad key x!")));
    CHECK(error.provider_message == "max_tokens context text; bad key [redacted]!");
  }
  SECTION("short keys are redacted on token boundaries and cleared in metadata") {
    config.api_key = "sk-123";
    auto short_key_response =
        rejection(401, error_with_message("key=sk-123 and sk-123"));
    short_key_response.headers = {{.name = "request-id", .value = "req-sk-123"}};
    const auto key_error = failed_turn(config, std::move(short_key_response));
    CHECK(key_error.provider_message == "key=[redacted] and [redacted]");
    CHECK(key_error.provider_request_id.empty());

    config.api_key = "abc";
    const auto token_error = failed_turn(
        config,
        rejection(
            401, R"({"error":{"type":"abc_error","message":"invalid api key: abc"}})"));
    CHECK(token_error.provider_message == "invalid api key: [redacted]");
    CHECK(token_error.provider_detail.empty());
  }
  SECTION("an error inside the stream") {
    const auto error = failed_turn(
        config, scripted_response("data: " + error_with_message(key) + "\n\n"));
    CHECK(error.provider_message == "[redacted]");
  }
  SECTION("a refusal, which arrives in a successful response") {
    const auto error = failed_turn(
        config,
        scripted_response(
            openai_delta(R"({"refusal":)" + schemacpp::escape_json_string(key) + "}") +
            openai_end("stop")));
    CHECK(error.category == ErrorCategory::refused);
    CHECK(error.provider_message == "[redacted]");
  }
}

TEST_CASE("the provider's explanation is one bounded line of clean UTF-8") {
  auto config = config_for(ProviderDialect::openai_compatible);

  SECTION("control characters and invalid UTF-8 are removed") {
    const auto error = failed_turn(
        config,
        rejection(400, "\tone\r\ntwo\x1b[31m\x7f \xC3\xA9\xC2\x9B\xFF\xE2\x82 \n"));
    CHECK(error.provider_message == "one  two[31m \xC3\xA9");
  }
  // The smallest queue budget still has room for a full message, so the length limit
  // applies to it and the rest of the diagnostic survives.
  SECTION("a long explanation is cut between characters") {
    config.limits.max_queued_event_bytes_per_turn = 4096;
    const std::string kept(maximum_message_bytes - 1, 'a');
    const auto error = failed_turn(
        config, rejection(400, error_with_message(kept + "\xC3\xA9 and more")));
    CHECK(error.provider_message == kept);
    CHECK(error.message == "provider rejected the request");
  }
}

TEST_CASE("unrecognized finish reasons never dispatch a completed tool call") {
  constexpr harnesscpp::testing::ToolUseBlock call{
      .id = "call-1", .name = "save", .arguments = R"({"text":"note"})"};

  SECTION("an OpenAI-compatible server reports an error after the call") {
    const auto error =
        failed_turn(config_for(ProviderDialect::openai_compatible),
                    scripted_response(harnesscpp::testing::openai_text_tool_stream(
                        "Saving.", {call}, "chatcmpl-error", "error")));
    CHECK(error.category == ErrorCategory::protocol);
  }
  SECTION("Anthropic reports an unknown stop reason") {
    const auto error = failed_turn(
        config_for(ProviderDialect::anthropic),
        scripted_response(anthropic_tool_stream({call}, "msg_unknown", "future")));
    CHECK(error.category == ErrorCategory::protocol);
  }
}

TEST_CASE("a response cut by the token limit names the limit") {
  auto anthropic = config_for(ProviderDialect::anthropic);
  auto openai = config_for(ProviderDialect::openai_compatible);
  constexpr std::string_view cut_call =
      "model output reached its token limit (SamplingConfig::max_tokens = 4096) before "
      "finishing a tool call";

  SECTION("Anthropic stops inside a tool call") {
    const auto error = failed_turn(
        anthropic,
        scripted_response(anthropic_tool_stream(
            {{.id = "call-1", .name = "save", .arguments = R"({"text":"ab)"}},
            "msg_cut", "max_tokens")));
    CHECK(error.category == ErrorCategory::resource_limit);
    CHECK(error.message == cut_call);
  }
  SECTION("OpenAI stops inside a tool call") {
    const auto error = failed_turn(
        openai, scripted_response(harnesscpp::testing::openai_text_tool_stream(
                    "Saving.",
                    {{.id = "call-1", .name = "save", .arguments = R"({"text":"ab)"}},
                    "chatcmpl-cut", "length")));
    CHECK(error.category == ErrorCategory::resource_limit);
    CHECK(error.message == cut_call);
  }
  SECTION("OpenAI stops before the call has a name, at the server's own limit") {
    openai.sampling.max_tokens = std::nullopt;
    const auto error = failed_turn(
        openai, scripted_response(
                    openai_delta(R"({"tool_calls":[{"index":0,"id":"call-1"}]})") +
                    openai_end("length")));
    CHECK(error.category == ErrorCategory::resource_limit);
    CHECK(error.message ==
          "model output reached its token limit (SamplingConfig::max_tokens is not "
          "set, so the server chose the limit) before finishing a tool call");
  }
  SECTION("the context window ran out, which a higher max_tokens cannot fix") {
    const auto error = failed_turn(
        anthropic,
        scripted_response(anthropic_tool_stream(
            {{.id = "call-1", .name = "save", .arguments = R"({"text":"ab)"}},
            "msg_cut", "model_context_window_exceeded")));
    CHECK(error.category == ErrorCategory::resource_limit);
    CHECK(error.message == "model output filled the model's context window before "
                           "finishing a tool call");
  }
  SECTION("reasoning used the whole limit") {
    openai.sampling.max_tokens = 64;
    anthropic.sampling.max_tokens = 64;
    // Claude was still thinking, so its block never ends.
    const std::string open_thinking =
        R"(data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})"
        "\n\n";
    for (const auto& error :
         {failed_turn(openai, scripted_response(openai_delta(R"({"content":""})") +
                                                openai_end("length"))),
          failed_turn(
              anthropic,
              scripted_response(frames::anthropic_message_start("msg_test", {}, 2) +
                                open_thinking +
                                frames::anthropic_message_end("max_tokens", 64)))}) {
      CHECK(error.category == ErrorCategory::resource_limit);
      CHECK(error.message ==
            "model output reached its token limit (SamplingConfig::max_tokens = 64) "
            "before producing any text or tool call; reasoning tokens count toward the "
            "limit");
    }
  }
  SECTION("plain text still completes") {
    for (const std::string_view reason :
         {"max_tokens", "model_context_window_exceeded"}) {
      CAPTURE(reason);
      const auto outcome = run_turn(
          anthropic,
          scripted_response(anthropic_text_then_delta(
              "Once upon", R"({"stop_reason":")" + std::string{reason} + "\"}")));
      REQUIRE(outcome.result);
      CHECK(outcome.result->text == "Once upon");
      CHECK(outcome.result->finish_reason == harnesscpp::FinishReason::length);
      CHECK(outcome.committed_messages == 2);
    }
  }
}

TEST_CASE("a refusal ends the turn as refused and commits nothing") {
  auto anthropic = config_for(ProviderDialect::anthropic);
  auto openai = config_for(ProviderDialect::openai_compatible);

  SECTION("Anthropic refuses after streaming some text") {
    const auto outcome = run_turn(
        anthropic,
        scripted_response(
            anthropic_text_then_delta(
                "Sure, first",
                R"({"stop_reason":"refusal","stop_details":{"type":"refusal",)"
                R"("category":"cyber","explanation":"This request was declined."}})"),
            "req-refused"));
    REQUIRE_FALSE(outcome.result);
    const auto& error = outcome.result.error();
    CHECK(outcome.streamed == "Sure, first");
    CHECK(outcome.committed_messages == 0);
    CHECK(error.category == ErrorCategory::refused);
    CHECK_FALSE(error.retryable);
    CHECK(error.message == "the model or its provider refused the request");
    CHECK(error.provider_message == "This request was declined.");
    CHECK(error.provider_detail == "anthropic:cyber");
    CHECK(error.provider_request_id == "req-refused");
  }
  SECTION("Anthropic gives details harness-cpp cannot read, or none") {
    for (const std::string_view details :
         {R"(null)", R"("text")",
          R"({"type":"refusal","category":null,"explanation":7})"}) {
      CAPTURE(details);
      const auto error =
          failed_turn(anthropic, scripted_response(anthropic_text_then_delta(
                                     "", R"({"stop_reason":"refusal","stop_details":)" +
                                             std::string{details} + "}")));
      CHECK(error.category == ErrorCategory::refused);
      CHECK(error.provider_message.empty());
      CHECK(error.provider_detail.empty());
    }
  }
  SECTION("OpenAI streams the refusal in place of content") {
    const auto error = failed_turn(
        openai,
        scripted_response(openai_delta(R"({"refusal":"I can't "})") +
                          openai_delta(R"({"refusal":"help."})") + openai_end("stop")));
    CHECK(error.category == ErrorCategory::refused);
    CHECK(error.provider_message == "I can't help.");
  }
  SECTION("a refusal field without text refuses nothing") {
    for (const std::string_view value : {"null", R"("")", "false"}) {
      CAPTURE(value);
      const auto outcome = run_turn(
          openai, scripted_response(openai_delta(R"({"content":"Saved.","refusal":)" +
                                                 std::string{value} + "}") +
                                    openai_end("stop")));
      REQUIRE(outcome.result);
      CHECK(outcome.result->text == "Saved.");
    }
  }
  SECTION("an OpenAI content filter stops a tool call, which never runs") {
    const auto error = failed_turn(
        openai, scripted_response(harnesscpp::testing::openai_text_tool_stream(
                    "Saving.", {{.id = "call-1", .name = "save", .arguments = "{}"}},
                    "chatcmpl-filter", "content_filter")));
    CHECK(error.category == ErrorCategory::refused);
    CHECK(error.provider_detail == "openai:content_filter");
  }
  SECTION("an interrupted OpenAI refusal does not retry or commit a later attempt") {
    openai.retry.max_attempts = 3;
    ScriptedResponse dropped{
        .headers = {{.name = "request-id", .value = "req-refused-drop"}},
        .body_chunks = {openai_delta(R"({"refusal":"I cannot assist with that."})")},
        .close_after_chunks = 1,
    };
    const auto outcome = run_turn(
        openai, {std::move(dropped),
                 scripted_response(openai_text_stream("Should never commit."))});
    REQUIRE_FALSE(outcome.result);
    CHECK(outcome.requests_sent == 1);
    CHECK(outcome.committed_messages == 0);
    const auto& error = outcome.result.error();
    CHECK(error.category == ErrorCategory::refused);
    CHECK_FALSE(error.retryable);
    CHECK(error.attempt == 1);
    CHECK(error.provider_message == "I cannot assist with that.");
    CHECK(error.provider_request_id == "req-refused-drop");
  }
  SECTION("an interrupted Anthropic refusal does not retry or commit a later attempt") {
    anthropic.retry.max_attempts = 3;
    ScriptedResponse dropped{
        .headers = {{.name = "request-id", .value = "req-anth-drop"}},
        .body_chunks =
            {frames::anthropic_message_start("msg_refused", {}, 2) +
             R"(data: {"type":"message_delta","delta":{"stop_reason":"refusal",)"
             R"("stop_details":{"category":"cyber","explanation":"Declined."}}})"
             "\n\n"},
        .close_after_chunks = 1,
    };
    const auto outcome = run_turn(
        anthropic, {std::move(dropped),
                    scripted_response(anthropic_text_stream("Should never commit."))});
    REQUIRE_FALSE(outcome.result);
    CHECK(outcome.requests_sent == 1);
    CHECK(outcome.committed_messages == 0);
    const auto& error = outcome.result.error();
    CHECK(error.category == ErrorCategory::refused);
    CHECK_FALSE(error.retryable);
    CHECK(error.attempt == 1);
    CHECK(error.provider_detail == "anthropic:cyber");
    CHECK(error.provider_message == "Declined.");
    CHECK(error.provider_request_id == "req-anth-drop");
  }
}
