#include "core/model.hpp"
#include "fixture_support.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace harnesscpp;
using namespace harnesscpp::detail;
using namespace harnesscpp::test_fixtures;

[[nodiscard]] ModelRequest request() {
  return ModelRequest{
      .system_prompt = "Be concise",
      .messages =
          {
              Message{
                  .role = Role::user,
                  .content =
                      {
                          TextBlock{.text = "Hel"},
                          TextBlock{.text = "lo"},
                      },
              },
              Message{
                  .role = Role::assistant,
                  .content =
                      {
                          TextBlock{.text = "Working"},
                          ToolCallBlock{
                              .id = "call-weather",
                              .name = "weather",
                              .arguments =
                                  schemacpp::Json{.text = R"({"city":"Paris"})"},
                          },
                      },
              },
              Message{
                  .role = Role::user,
                  .content =
                      {
                          ToolResultBlock{
                              .tool_call_id = "call-weather",
                              .result =
                                  schemacpp::Json{.text = R"({"temperature":21})"},
                          },
                          ToolResultBlock{
                              .tool_call_id = "call-other",
                              .result =
                                  schemacpp::Json{.text = R"({"error":"closed"})"},
                              .is_error = true,
                          },
                      },
              },
          },
      .tools = std::make_shared<const std::vector<ToolDefinition>>(
          std::vector<ToolDefinition>{
              ToolDefinition{
                  .name = "weather",
                  .description = "Get weather",
                  .input_schema =
                      schemacpp::Json{.text =
                                          R"({"type":"object","required":["city"]})"},
              },
          }),
      .sampling =
          SamplingConfig{
              .temperature = 1.5,
              .top_p = 0.0,
              .max_tokens = 64,
          },
  };
}

void require_invalid_request(const Config& value, const ModelRequest& model_request) {
  const auto adapter = openai_adapter();
  const auto encoded = adapter->make_request(value, model_request);
  REQUIRE_FALSE(encoded);
  CHECK(encoded.error().category == ErrorCategory::invalid_config);
  CHECK(encoded.error().message.find("sanitized-key") == std::string::npos);
}

} // namespace

TEST_CASE("OpenAI request carries its endpoint and headers") {
  const auto adapter = openai_adapter();
  const auto encoded = adapter->make_request(openai_config(), request());
  REQUIRE(encoded);
  CHECK(encoded->url == "https://api.openai.test/v1/chat/completions");
  // The transport prefixes body-derived error tokens with this namespace, so it
  // must match the one the stream decoder uses.
  CHECK(encoded->provider_namespace == "openai");
  CHECK(header(*encoded, "content-type") == "application/json");
  CHECK(header(*encoded, "accept") == "text/event-stream");
  CHECK(header(*encoded, "authorization") == "Bearer sanitized-key");
}

TEST_CASE("OpenAI request omits max_tokens when the sampling value is unset") {
  const auto adapter = openai_adapter();
  auto model_request = request();
  model_request.sampling.max_tokens.reset();

  const auto encoded = adapter->make_request(openai_config(), model_request);
  REQUIRE(encoded);
  CHECK(encoded->body.find("max_tokens") == std::string::npos);
  CHECK(encoded->body.find(R"("temperature":1.5)") != std::string::npos);
}

TEST_CASE("OpenAI's own service gets the token limit it knows and no schema in the "
          "prompt") {
  const auto adapter = openai_adapter();
  auto model_request = request();
  model_request.answer_format = std::make_shared<const AnswerFormat>(AnswerFormat{
      .name = "answer",
      .schema = {.text = R"({"type":"object","description":"shown"})"},
      .wire_schema = {.text = R"({"type":"object"})"},
  });
  constexpr std::array cases{
      std::pair{"https://api.openai.com/v1", true},
      std::pair{"https://API.OpenAI.com:443", true},
      std::pair{"https://unit.openai.azure.com/openai/v1", true},
      std::pair{"http://localhost:11434/v1", false},
      std::pair{"https://api.openai.com.example.test", false},
      std::pair{"https://gateway.test/api.openai.com/v1", false},
  };
  for (const auto& [base, is_openai] : cases) {
    INFO(base);
    const auto encoded = adapter->make_request(openai_config(base), model_request);
    REQUIRE(encoded);
    CHECK(encoded->body.contains(R"("max_completion_tokens":64)") == is_openai);
    CHECK(encoded->body.contains(R"("max_tokens":64)") != is_openai);
    CHECK(encoded->body.contains("shown") != is_openai);
  }
}

TEST_CASE("OpenAI request sends a configured seed and omits an unset one") {
  const auto adapter = openai_adapter();
  auto model_request = request();

  const auto unseeded = adapter->make_request(openai_config(), model_request);
  REQUIRE(unseeded);
  CHECK(unseeded->body.find(R"("seed")") == std::string::npos);

  model_request.sampling.seed = std::numeric_limits<std::uint32_t>::max();
  const auto seeded = adapter->make_request(openai_config(), model_request);
  REQUIRE(seeded);
  CHECK(seeded->body.find(R"("seed":4294967295)") != std::string::npos);
}

TEST_CASE("OpenAI request can disable reasoning without changing the default") {
  const auto adapter = openai_adapter();
  auto no_reasoning = openai_config();
  no_reasoning.reasoning_mode = ReasoningMode::disabled;

  const auto encoded = adapter->make_request(no_reasoning, request());
  REQUIRE(encoded);
  CHECK(encoded->body.find(R"("reasoning_effort":"none")") != std::string::npos);
}

TEST_CASE("OpenAI endpoint normalization accepts only the documented base forms") {
  const auto adapter = openai_adapter();
  constexpr std::array cases{
      std::pair{"https://example.test", "https://example.test/v1/chat/completions"},
      std::pair{"https://example.test/", "https://example.test/v1/chat/completions"},
      std::pair{"https://example.test/proxy/v1",
                "https://example.test/proxy/v1/chat/completions"},
      std::pair{"https://example.test/proxy/v1/",
                "https://example.test/proxy/v1/chat/completions"},
      std::pair{"https://example.test/proxy/v1/chat/completions/",
                "https://example.test/proxy/v1/chat/completions"},
      std::pair{"https://example.test/chat/completions",
                "https://example.test/chat/completions/v1/chat/completions"},
  };
  const auto model_request = request();
  for (const auto& [base, expected] : cases) {
    INFO(base);
    const auto encoded = adapter->make_request(openai_config(base), model_request);
    REQUIRE(encoded);
    CHECK(encoded->url == expected);
    CHECK(header(*encoded, "accept") == "text/event-stream");
  }
}

TEST_CASE("OpenAI authentication is optional for local servers") {
  const auto adapter = openai_adapter();
  auto local = openai_config("http://localhost:11434/v1");
  local.api_key.clear();
  const auto encoded = adapter->make_request(local, request());
  REQUIRE(encoded);
  CHECK(header(*encoded, "authorization").empty());
}

TEST_CASE("OpenAI request preserves assistant text-only and tool-only shapes") {
  const auto adapter = openai_adapter();
  auto model_request = request();
  model_request.system_prompt.clear();
  model_request.messages = {
      Message{.role = Role::assistant,
              .content = {TextBlock{.text = "plain response"}}},
      Message{.role = Role::assistant,
              .content = {ToolCallBlock{
                  .id = "call",
                  .name = "lookup",
                  .arguments = schemacpp::Json{.text = "{}"},
              }}},
  };
  model_request.tools.reset();
  model_request.sampling.top_p.reset();

  const auto encoded = adapter->make_request(openai_config(), model_request);
  REQUIRE(encoded);
  CHECK(encoded->body.find(R"("content":"plain response")") != std::string::npos);
  CHECK(encoded->body.find(R"("content":null)") != std::string::npos);
  CHECK(encoded->body.find(R"("top_p")") == std::string::npos);
  CHECK(encoded->body.find(R"("tools")") == std::string::npos);
}

// Embedded JSON payloads are covered by the matrix in request_encoding_tests.cpp;
// these are the neutral shapes the Chat Completions wire cannot carry.
TEST_CASE("OpenAI request rejects malformed tool boundary fields") {
  auto invalid = request();
  std::get<ToolCallBlock>(invalid.messages[1].content[1]).id.clear();
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  std::get<ToolCallBlock>(invalid.messages[1].content[1]).name.clear();
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  std::get<ToolResultBlock>(invalid.messages[2].content[0]).tool_call_id.clear();
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  invalid.messages[1].content = {
      ToolResultBlock{.tool_call_id = "call", .result = schemacpp::Json{.text = "{}"}}};
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  invalid.messages.front().content.push_back(
      ToolResultBlock{.tool_call_id = "call", .result = schemacpp::Json{.text = "{}"}});
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  invalid.messages.front().content = {
      TextBlock{},
      ToolResultBlock{.tool_call_id = "call", .result = schemacpp::Json{.text = "{}"}},
  };
  require_invalid_request(openai_config(), invalid);

  invalid = request();
  invalid.tools = std::make_shared<const std::vector<ToolDefinition>>(
      std::vector<ToolDefinition>{{.name = "",
                                   .description = "lookup",
                                   .input_schema = {.text = R"({"type":"object"})"}}});
  require_invalid_request(openai_config(), invalid);
}

TEST_CASE("OpenAI answer format honors strict explicitly and sends beside tools") {
  const auto adapter = openai_adapter();
  const schemacpp::Json schema{
      .text =
          R"({"type":"object","properties":{"a":{"type":"string"}},"required":["a"],"additionalProperties":false})"};

  for (const bool strict : {false, true}) {
    auto format = adapter->answer_format(schema, strict);
    REQUIRE(format);
    CHECK(format->strict == strict);
    CHECK(format->beside_tools);
    format->name = "answer";

    auto model_request = request();
    model_request.answer_format =
        std::make_shared<const AnswerFormat>(std::move(*format));
    const auto encoded = adapter->make_request(openai_config(), model_request);
    REQUIRE(encoded);
    const auto body = json_view(encoded->body);
    CHECK(body.find("tools"));
    const auto json_schema = body.at_pointer("/response_format/json_schema");
    REQUIRE(json_schema);
    if (strict) {
      CHECK(json_schema->find("strict")->boolean() == true);
    } else {
      CHECK_FALSE(json_schema->find("strict"));
    }
  }
}
