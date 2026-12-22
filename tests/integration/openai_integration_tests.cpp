#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <harnesscpp/harnesscpp.hpp>
#include <optional>
#include <schemacpp/codec.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace harnesscpp::test_support;

namespace {

constexpr std::string_view openai_tool_call_fixture =
    R"(data: {"id":"chatcmpl-tools","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":"call-a","type":"function","function":{"name":"lookup","arguments":"{\"city\":"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-tools","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"Boston\"}"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-tools","object":"chat.completion.chunk","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]}

data: {"id":"chatcmpl-tools","object":"chat.completion.chunk","choices":[],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}}

data: [DONE]

)";

const std::string openai_final_stream =
    openai_text_stream("sunny", "chatcmpl-final", "stop", 9, 2);

const std::string anthropic_final_stream =
    anthropic_text_stream("anthropic", "msg-final", "end_turn", {}, 2, 1);

[[nodiscard]] harnesscpp::Config openai_config() {
  auto config = test_config();
  config.api_key.clear();
  config.model = "local-model";
  config.dialect = harnesscpp::ProviderDialect::openai_compatible;
  return config;
}

[[nodiscard]] harnesscpp::Config anthropic_config() {
  auto config = test_config();
  config.api_key = "anthropic-test-key";
  config.model = "anthropic-model";
  return config;
}

// Splitting the stream into single-byte chunks proves the decoder reassembles
// frames that arrive without regard for event boundaries.
[[nodiscard]] ScriptedResponse byte_chunked_response(const std::string_view stream,
                                                     std::string request_id) {
  ScriptedResponse response{
      .headers = {{.name = "request-id", .value = std::move(request_id)}},
  };
  response.body_chunks.reserve(stream.size());
  for (const char byte : stream) {
    response.body_chunks.emplace_back(1, byte);
  }
  return response;
}

[[nodiscard]] harnesscpp::ToolDefinition lookup_tool() {
  return {
      .name = "lookup",
      .description = "Look up a city",
      .input_schema =
          {
              .text =
                  R"({"type":"object","properties":{"city":{"type":"string"}},"required":["city"],"additionalProperties":false})",
          },
  };
}

struct MoveArguments {
  std::string direction{};
};

struct MoveResult {
  std::string outcome{};
};

} // namespace

TEST_CASE("a handler refusal reaches the model in the OpenAI tool message") {
  auto fixture = make_harness_fixture(
      openai_config(),
      {
          scripted_response(openai_tool_stream({
              {.id = "call-a", .name = "move", .arguments = R"({"direction":"north"})"},
          })),
          scripted_response(openai_text_stream("done")),
      });
  REQUIRE(fixture.harness.tools().add<MoveArguments>(
      {.name = "move", .description = "Move the player one square"},
      [](MoveArguments) -> schemacpp::Result<MoveResult> {
        return schemacpp::fail("a wall blocks the way north",
                               "secret application message");
      }));

  REQUIRE(fixture.harness.send_and_wait(fixture.conversation, "Move north."));

  const auto recorded = fixture.server.requests();
  REQUIRE(recorded.size() == 2);
  const auto& resend = recorded.back().body;
  CHECK(resend.find(R"("role":"tool")") != std::string::npos);
  CHECK(resend.find(R"({\"error\":\"a wall blocks the way north\"})") !=
        std::string::npos);
  CHECK(resend.find("secret") == std::string::npos);
}

// Azure opens a stream with content filter results and no choices, and some compatible
// servers finish a tool call with `stop`.
TEST_CASE("a tool round survives an empty first chunk and a stop finish") {
  auto stream = openai_tool_stream(
      {{.id = "call-a", .name = "lookup", .arguments = R"({"city":"Boston"})"}});
  constexpr std::string_view finish = R"("finish_reason":"tool_calls")";
  stream.replace(stream.find(finish), finish.size(), R"("finish_reason":"stop")");
  stream.insert(
      0,
      R"(data: {"choices":[],"created":0,"id":"","model":"","object":"","prompt_filter_results":[{"prompt_index":0,"content_filter_results":{}}]})"
      "\n\n");
  auto fixture =
      make_harness_fixture(openai_config(), {scripted_response(stream),
                                             scripted_response(openai_final_stream)});
  REQUIRE(fixture.harness.tools().add_dynamic(lookup_tool(),
                                              static_handler(R"({"high":21})")));

  const auto completion =
      unwrap(fixture.harness.send_and_wait(fixture.conversation, "Weather in Boston?"));

  CHECK(completion.text == "sunny");
  CHECK(completion.tool_round_count == 1);
  CHECK(completion.usage.input_tokens == 13);
}

TEST_CASE("OpenAI-compatible config drives a fragmented transactional tool round") {
  auto server = start_server();
  server.enqueue(
      byte_chunked_response(openai_tool_call_fixture, "openai-tool-request"));
  server.enqueue(byte_chunked_response(openai_final_stream, "openai-final-request"));
  auto config = openai_config();
  // The endpoint path is appended to a base URL that already ends in /v1/.
  config.base_url = server.url() + "/v1/";
  auto harness = unwrap(harnesscpp::Harness::create(config));

  std::string arguments;
  std::thread::id handler_thread;
  REQUIRE(harness.tools().add_dynamic(
      lookup_tool(), [&](schemacpp::Json value) -> harnesscpp::Result<schemacpp::Json> {
        arguments = std::move(value.text);
        handler_thread = std::this_thread::get_id();
        return schemacpp::Json{.text = R"({"forecast":"sunny"})"};
      }));
  auto conversation = harnesscpp::Conversation::create(
      {.system_prompt = "Use the lookup tool before answering."});
  std::vector<std::string> timeline;
  std::optional<harnesscpp::Completion> completion;
  auto turn =
      harness.send(conversation, "Weather in Boston?",
                   {
                       .on_tool_call =
                           [&](const harnesscpp::ToolCall& call) {
                             timeline.push_back("tool:" + call.name);
                           },
                       .on_finished =
                           [&](harnesscpp::Result<harnesscpp::Completion> finished) {
                             REQUIRE(finished);
                             timeline.emplace_back("complete");
                             completion = std::move(*finished);
                           },
                   });
  REQUIRE(turn);
  REQUIRE(pump_until(harness, [&] { return completion.has_value(); }));

  CHECK(arguments == R"({"city":"Boston"})");
  CHECK(handler_thread == std::this_thread::get_id());
  CHECK(timeline == std::vector<std::string>{"tool:lookup", "complete"});
  CHECK(completion->text == "sunny");
  CHECK(completion->usage.input_tokens == 13);
  CHECK(completion->usage.output_tokens == 5);
  CHECK(completion->provider_request_id == "openai-final-request");
  CHECK(conversation.message_count() == 4);

  const auto recorded = server.requests();
  REQUIRE(recorded.size() == 2);
  for (const auto& request : recorded) {
    CHECK(request.target == "/v1/chat/completions");
    CHECK(request.body.find("anthropic") == std::string::npos);
    CHECK(request.body.find(R"("model":"local-model")") != std::string::npos);
  }
  const auto& initial = recorded.front();
  CHECK(initial.body.find(R"("role":"system")") != std::string::npos);
  CHECK(initial.body.find(R"("type":"function")") != std::string::npos);
  CHECK(initial.body.find(R"("include_usage":true)") != std::string::npos);
  const auto& resend = recorded.back().body;
  CHECK(resend.find(R"("role":"tool")") != std::string::npos);
  CHECK(resend.find(R"("tool_call_id":"call-a")") != std::string::npos);
  CHECK(resend.find(R"({\"forecast\":\"sunny\"})") != std::string::npos);
}

TEST_CASE("concurrent Harnesses keep Anthropic and OpenAI dialect state isolated") {
  auto anthropic = make_harness_fixture(
      anthropic_config(),
      {byte_chunked_response(anthropic_final_stream, "anthropic-request")});
  auto openai = make_harness_fixture(
      openai_config(), {byte_chunked_response(openai_final_stream, "openai-request")});

  std::optional<harnesscpp::Completion> anthropic_completion;
  std::optional<harnesscpp::Completion> openai_completion;
  const auto capture = [](std::optional<harnesscpp::Completion>& target) {
    return harnesscpp::TurnCallbacks{
        .on_finished =
            [&target](harnesscpp::Result<harnesscpp::Completion> finished) {
              REQUIRE(finished);
              target = std::move(*finished);
            },
    };
  };
  auto anthropic_turn = anthropic.harness.send(anthropic.conversation, "first",
                                               capture(anthropic_completion));
  auto openai_turn =
      openai.harness.send(openai.conversation, "second", capture(openai_completion));
  REQUIRE(anthropic_turn);
  REQUIRE(openai_turn);

  // Both workers run at once; each Harness delivers only its own turn.
  REQUIRE(pump_until(anthropic.harness, [&anthropic_completion] {
    return anthropic_completion.has_value();
  }));
  REQUIRE(pump_until(openai.harness,
                     [&openai_completion] { return openai_completion.has_value(); }));

  CHECK(anthropic_completion->text == "anthropic");
  CHECK(openai_completion->text == "sunny");
  const auto anthropic_recorded = anthropic.server.requests();
  const auto openai_recorded = openai.server.requests();
  REQUIRE(anthropic_recorded.size() == 1);
  REQUIRE(openai_recorded.size() == 1);
  CHECK(anthropic_recorded.front().target == "/v1/messages");
  CHECK(openai_recorded.front().target == "/v1/chat/completions");
  CHECK(anthropic_recorded.front().body.find("stream_options") == std::string::npos);
  CHECK(openai_recorded.front().body.find("stream_options") != std::string::npos);
}
