#include "core/model.hpp"
#include "core/provider.hpp"
#include "fixture_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <memory>
#include <optional>
#include <schemacpp/schemacpp.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace harnesscpp;
using namespace harnesscpp::detail;
using namespace harnesscpp::test_fixtures;

// Every embedded payload below is spelled exactly as harness-cpp's own codec would
// have written it, because that is what reaches an adapter in production: the
// turn machine canonicalizes tool-call arguments, dispatch canonicalizes
// results, and registration drops whitespace from schemas.
constexpr auto weather_arguments =
    std::string_view{R"({"city":"Paris","options":{"units":"metric","verbose":true}})"};
constexpr auto almanac_arguments =
    std::string_view{R"({"query":{"city":"Berlin","days":[1,2,3]}})"};
constexpr auto weather_result =
    std::string_view{R"({"city":"Paris","forecast":{"high":21,"low":11}})"};
constexpr auto almanac_result = std::string_view{R"({"error":"almanac unavailable"})"};
constexpr auto weather_schema = std::string_view{
    R"({"properties":{"city":{"type":"string"},"options":{"properties":{"units":{"type":"string"}},"type":"object"}},"required":["city"],"type":"object"})"};
constexpr auto almanac_schema = std::string_view{
    R"({"properties":{"query":{"properties":{"days":{"items":{"type":"integer"},"type":"array"}},"type":"object"}},"required":["query"],"type":"object"})"};

// Text in two blocks with bytes that need escaping, an assistant turn with two
// nested-object tool calls, one plain and one error tool result, a following user
// message, and two tools with nested schemas.
[[nodiscard]] ModelRequest tool_history_request() {
  return ModelRequest{
      .system_prompt = "Be concise",
      .history = std::make_shared<const std::vector<Message>>(std::vector<Message>{
          Message{.role = Role::user,
                  .content =
                      {
                          TextBlock{.text = "Weather in "},
                          TextBlock{.text = "\"Paris\" caf\xC3\xA9?\x1b[0m\n"},
                      }},
          Message{
              .role = Role::assistant,
              .content =
                  {
                      TextBlock{.text = "Checking."},
                      ToolCallBlock{
                          .id = "call-a",
                          .name = "weather",
                          .arguments =
                              schemacpp::Json{.text = std::string{weather_arguments}},
                      },
                      ToolCallBlock{
                          .id = "call-b",
                          .name = "almanac",
                          .arguments =
                              schemacpp::Json{.text = std::string{almanac_arguments}},
                      },
                  }},
          Message{.role = Role::user,
                  .content =
                      {
                          ToolResultBlock{
                              .tool_call_id = "call-a",
                              .result =
                                  schemacpp::Json{.text = std::string{weather_result}},
                          },
                          ToolResultBlock{
                              .tool_call_id = "call-b",
                              .result =
                                  schemacpp::Json{.text = std::string{almanac_result}},
                              .is_error = true,
                          },
                      }},
      }),
      .messages =
          {
              Message{.role = Role::user,
                      .content = {TextBlock{.text = "And tomorrow?"}}},
          },
      .tools = std::make_shared<const std::vector<ToolDefinition>>(
          std::vector<ToolDefinition>{
              ToolDefinition{
                  .name = "weather",
                  .description = "Get weather",
                  .input_schema = schemacpp::Json{.text = std::string{weather_schema}},
              },
              ToolDefinition{
                  .name = "almanac",
                  .description = "",
                  .input_schema = schemacpp::Json{.text = std::string{almanac_schema}},
              },
          }),
      .sampling =
          SamplingConfig{
              .temperature = 0.25,
              .top_p = 0.0,
              .max_tokens = 64,
          },
  };
}

// Harness::send() copies the model into the request; so does this.
[[nodiscard]] std::string encoded_body(const Config& config, ModelRequest request) {
  request.model = config.model;
  const auto adapter = make_provider_adapter(config.dialect);
  REQUIRE(adapter);
  const auto encoded = adapter->make_request(config, request);
  REQUIRE(encoded);
  return encoded->body;
}

} // namespace

TEST_CASE("Anthropic request over a tool history matches the encoder golden") {
  const auto body = encoded_body(anthropic_config(), tool_history_request());
  CHECK(canonical(body) == canonical(harnesscpp::test_fixtures::anthropic_fixture(
                               "request_tool_history.json")));
}

TEST_CASE("OpenAI request over a tool history matches the encoder golden") {
  const auto body = encoded_body(openai_config(), tool_history_request());
  CHECK(canonical(body) == canonical(harnesscpp::test_fixtures::openai_fixture(
                               "request_tool_history.json")));
}

TEST_CASE("request encoders omit the options a request leaves unset") {
  const ModelRequest request{
      .messages = {Message{.role = Role::user, .content = {TextBlock{}}}},
      .tools = std::make_shared<const std::vector<ToolDefinition>>(),
      .sampling = SamplingConfig{.max_tokens = 16},
  };
  CHECK(
      canonical(encoded_body(anthropic_config(), request)) ==
      canonical(
          R"({"max_tokens":16,"messages":[{"content":[{"text":"","type":"text"}],"role":"user"}],"model":"claude-test","stream":true})"));
  auto cached = anthropic_config();
  cached.prompt_caching = true;
  CHECK(
      canonical(encoded_body(cached, request)) ==
      canonical(
          R"({"cache_control":{"type":"ephemeral"},"max_tokens":16,"messages":[{"content":[{"text":"","type":"text"}],"role":"user"}],"model":"claude-test","stream":true})"));
  CHECK(
      canonical(encoded_body(openai_config(), request)) ==
      canonical(
          R"({"max_completion_tokens":16,"messages":[{"content":"","role":"user"}],"model":"chat-model","stream":true,"stream_options":{"include_usage":true}})"));
}

TEST_CASE("request encoders serialize temperature canonically when set and omit it "
          "when unset") {
  auto make_request = [](const std::optional<double> temperature) {
    return ModelRequest{
        .messages = {Message{.role = Role::user, .content = {TextBlock{.text = "hi"}}}},
        .sampling = SamplingConfig{.temperature = temperature, .max_tokens = 16},
    };
  };

  for (const auto& config : {anthropic_config(), openai_config()}) {
    INFO(config.model);
    CHECK_FALSE(json_view(encoded_body(config, make_request(std::nullopt)))
                    .find("temperature")
                    .has_value());
    for (const auto& [value, expected] : {std::pair{0.0, std::string_view{"0"}},
                                          std::pair{0.25, std::string_view{"0.25"}},
                                          std::pair{1.0, std::string_view{"1"}}}) {
      const auto body = encoded_body(config, make_request(value));
      const auto field = json_view(body).find("temperature");
      REQUIRE(field);
      CHECK(field->to_json().text == expected);
      CHECK(body.find(std::string{R"("temperature":)"} + std::string{expected}) !=
            std::string::npos);
    }
  }

  for (const auto& [value, expected] : {std::pair{1.5, std::string_view{"1.5"}},
                                        std::pair{2.0, std::string_view{"2"}}}) {
    const auto body = encoded_body(openai_config(), make_request(value));
    const auto field = json_view(body).find("temperature");
    REQUIRE(field);
    CHECK(field->to_json().text == expected);
    CHECK(body.find(std::string{R"("temperature":)"} + std::string{expected}) !=
          std::string::npos);
  }
}

TEST_CASE("request encoders mark only strict tools, where each dialect expects it") {
  auto request = tool_history_request();
  request.tools =
      std::make_shared<const std::vector<ToolDefinition>>(std::vector<ToolDefinition>{
          {.name = "loose",
           .input_schema = schemacpp::Json{.text = R"({"type":"object"})"}},
          {.name = "held",
           .input_schema = schemacpp::Json{.text = R"({"type":"object"})"},
           .strict = true},
      });

  const auto anthropic = json_view(encoded_body(anthropic_config(), request));
  CHECK_FALSE(anthropic.at_pointer("/tools/0/strict"));
  CHECK(anthropic.at_pointer("/tools/1")->source() ==
        R"({"description":"","input_schema":{"type":"object"},"name":"held",)"
        R"("strict":true})");

  const auto openai = json_view(encoded_body(openai_config(), request));
  CHECK_FALSE(openai.at_pointer("/tools/0/function/strict"));
  CHECK(openai.at_pointer("/tools/1/function")->source() ==
        R"({"description":"","name":"held","parameters":{"type":"object"},)"
        R"("strict":true})");
}

TEST_CASE("request encoders emit tool_choice none only when tools are offered") {
  SECTION("a request with tools disables further calls while keeping tools") {
    auto request = tool_history_request();
    request.disable_tools = true;

    const auto anthropic = json_view(encoded_body(anthropic_config(), request));
    REQUIRE(anthropic.find("tool_choice"));
    CHECK(anthropic.find("tool_choice")->to_json().text == R"({"type":"none"})");
    REQUIRE(anthropic.find("tools"));
    CHECK(anthropic.find("tools")->size() == 2);

    const auto openai = json_view(encoded_body(openai_config(), request));
    REQUIRE(openai.find("tool_choice"));
    CHECK(openai.find("tool_choice")->to_json().text == R"("none")");
    REQUIRE(openai.find("tools"));
    CHECK(openai.find("tools")->size() == 2);
  }

  SECTION("request without tools omits tool_choice even when disabled") {
    for (const auto& empty_schema :
         {SchemaSnapshot{}, std::make_shared<const std::vector<ToolDefinition>>()}) {
      const ModelRequest request{
          .messages = {Message{.role = Role::user,
                               .content = {TextBlock{.text = "hello"}}}},
          .tools = empty_schema,
          .disable_tools = true,
          .sampling = SamplingConfig{.max_tokens = 16},
      };

      const auto anthropic = json_view(encoded_body(anthropic_config(), request));
      CHECK_FALSE(anthropic.find("tools"));
      CHECK_FALSE(anthropic.find("tool_choice"));

      const auto openai = json_view(encoded_body(openai_config(), request));
      CHECK_FALSE(openai.find("tools"));
      CHECK_FALSE(openai.find("tool_choice"));
    }
  }
}

namespace {

// A payload placed where each adapter embeds one, so the rejection contract can
// be asserted per field: schemas and arguments must be objects, results any JSON.
enum class Embedded { schema, answer_schema, arguments, result };

[[nodiscard]] ModelRequest request_embedding(const Embedded where,
                                             const std::string_view text) {
  ModelRequest request{.sampling = SamplingConfig{.max_tokens = 64}};
  auto schema = std::string{R"({"type":"object"})"};
  auto arguments = std::string{R"({"a":1})"};
  auto result = std::string{R"({"ok":true})"};
  if (where == Embedded::schema) {
    schema = std::string{text};
  } else if (where == Embedded::answer_schema) {
    request.answer_format = std::make_shared<const AnswerFormat>(AnswerFormat{
        .name = "answer",
        .wire_schema = schemacpp::Json{.text = std::string{text}},
    });
  } else if (where == Embedded::arguments) {
    arguments = std::string{text};
  } else {
    result = std::string{text};
  }
  request.tools = std::make_shared<const std::vector<ToolDefinition>>(
      std::vector<ToolDefinition>{ToolDefinition{
          .name = "lookup",
          .description = "Look a value up",
          .input_schema = schemacpp::Json{.text = std::move(schema)},
      }});
  request.messages = {
      Message{.role = Role::user, .content = {TextBlock{.text = "go"}}},
      Message{.role = Role::assistant,
              .content = {ToolCallBlock{
                  .id = "call-a",
                  .name = "lookup",
                  .arguments = schemacpp::Json{.text = std::move(arguments)}}}},
      Message{.role = Role::user,
              .content = {ToolResultBlock{
                  .tool_call_id = "call-a",
                  .result = schemacpp::Json{.text = std::move(result)}}}},
  };
  return request;
}

[[nodiscard]] bool encodes(const Config& config, const ModelRequest& request) {
  const auto adapter = make_provider_adapter(config.dialect);
  REQUIRE(adapter);
  const auto encoded = adapter->make_request(config, request);
  if (!encoded) {
    CHECK(encoded.error().category == ErrorCategory::invalid_config);
    CHECK(encoded.error().message.find(config.api_key) == std::string::npos);
    return false;
  }
  // Whatever was spliced, the body itself must still be one JSON document.
  CHECK(schemacpp::JsonView::parse(schemacpp::Json{.text = encoded->body}));
  return true;
}

struct EmbeddedCase {
  std::string_view name{};
  std::string_view text{};
  bool object_accepted{};
  bool value_accepted{};
};

} // namespace

TEST_CASE(
    "request encoders preserve embedded JSON and spell sampling numbers canonically") {
  constexpr std::string_view schema = R"({ "z": 1.00, "a": true })";
  auto request = request_embedding(Embedded::schema, schema);
  request.answer_format = std::make_shared<const AnswerFormat>(AnswerFormat{
      .name = "answer",
      .wire_schema = schemacpp::Json{.text = std::string{schema}},
  });
  request.sampling.temperature = 1e-7;
  request.sampling.top_p = 1e-5;
  for (const auto& config : {anthropic_config(), openai_config()}) {
    INFO(config.model);
    const auto body = encoded_body(config, request);
    const auto first = body.find(schema);
    REQUIRE(first != std::string::npos);
    CHECK(body.find(schema, first + schema.size()) != std::string::npos);
    CHECK(body.contains(R"("temperature":1E-7)"));
    CHECK(body.contains(R"("top_p":1E-5)"));
  }
}

// The encoders are the last check in front of the wire for a ModelRequest
// assembled by hand, so the splice is preceded by a validation of every byte of
// each embedded payload, not a look at its first and last characters.
TEST_CASE("request encoders validate embedded JSON before splicing it") {
  static constexpr EmbeddedCase cases[] = {
      {"malformed interior", R"({"x":})", false, false},
      {"not JSON at all", "not-json", false, false},
      {"sibling injection", R"({} , "injected": true, "unused": {})", false, false},
      {"truncated object", R"({"a":1)", false, false},
      {"trailing garbage", R"({"a":1} x)", false, false},
      {"second document", R"({"a":1}{"b":2})", false, false},
      {"empty", "", false, false},
      {"whitespace only", "  \n", false, false},
      {"array root", "[1]", false, true},
      {"null root", "null", false, true},
      {"scalar root", R"("abc")", false, true},
      {"object with surrounding whitespace", " {\"a\":1} \n", true, true},
      {"canonical object", R"({"a":1})", true, true},
  };
  for (const auto& config : {anthropic_config(), openai_config()}) {
    for (const auto& item : cases) {
      INFO(config.model << ": " << item.name);
      CHECK(encodes(config, request_embedding(Embedded::schema, item.text)) ==
            item.object_accepted);
      CHECK(encodes(config, request_embedding(Embedded::answer_schema, item.text)) ==
            item.object_accepted);
      CHECK(encodes(config, request_embedding(Embedded::arguments, item.text)) ==
            item.object_accepted);
      CHECK(encodes(config, request_embedding(Embedded::result, item.text)) ==
            item.value_accepted);
    }
  }
}

namespace {

[[nodiscard]] ModelRequest text_request(std::string text) {
  return ModelRequest{
      .messages = {Message{.role = Role::user,
                           .content = {TextBlock{.text = std::move(text)}}}},
      .sampling = SamplingConfig{.max_tokens = 16},
  };
}

} // namespace

TEST_CASE("both providers retain Base64 schema keywords on registered tools") {
  struct Attachment {
    [[= schemacpp::keyword_string{"contentMediaType",
                                  "image/png"}]] std::vector<std::byte>
        data;
  };
  auto request = text_request("Get the image");
  request.tools =
      std::make_shared<const std::vector<ToolDefinition>>(std::vector<ToolDefinition>{
          ToolDefinition{
              .name = "upload",
              .input_schema = {.text =
                                   std::string{schemacpp::input_schema_v<Attachment>}}},
      });
  for (const auto& [config, pointer] :
       {std::pair{anthropic_config(), "/tools/0/input_schema/properties/data"},
        std::pair{openai_config(), "/tools/0/function/parameters/properties/data"}}) {
    CAPTURE(config.model);
    const auto body = json_view(encoded_body(config, request));
    const auto property = body.at_pointer(pointer);
    REQUIRE(property);
    CHECK(
        property->to_json().text ==
        R"({"contentEncoding":"base64","contentMediaType":"image/png","type":"string"})");
  }
}

TEST_CASE("request encoders reject text that is not UTF-8 instead of sending it") {
  // A body holding such a string would not be JSON, so it fails before transport.
  for (const auto& config : {anthropic_config(), openai_config()}) {
    INFO(config.model);
    const auto adapter = make_provider_adapter(config.dialect);
    const auto encoded = adapter->make_request(config, text_request("caf\xFF"));
    REQUIRE_FALSE(encoded);
    CHECK(encoded.error().category == ErrorCategory::invalid_config);
    CHECK(encoded.error().message.ends_with(
        "request: the value holds a string that is not valid UTF-8, so it cannot be "
        "JSON"));
  }
}

TEST_CASE("the deepest tool arguments the turn accepts fit an Anthropic body") {
  // TurnMachine accepts arguments 251 deep; the body holds them five levels down.
  auto request = text_request("t");
  request.messages.push_back(Message{
      .role = Role::assistant,
      .content = {ToolCallBlock{
          .id = "call-1",
          .name = "tool",
          .arguments = schemacpp::Json{.text = "{\"a\":" + std::string(250, '[') +
                                               std::string(250, ']') + "}"},
      }},
  });
  const auto config = anthropic_config();
  const auto adapter = make_provider_adapter(config.dialect);
  CHECK(adapter->make_request(config, request));
}

TEST_CASE("Anthropic encoder omits unsigned thinking blocks and maps held thinking by "
          "message index") {
  auto request = text_request("go");
  request.history = std::make_shared<const std::vector<Message>>(std::vector<Message>{
      Message{.role = Role::user, .content = {TextBlock{.text = "earlier"}}},
      Message{.role = Role::assistant, .content = {TextBlock{.text = "done"}}},
  });
  request.messages.push_back(Message{
      .role = Role::assistant,
      .content = {TextBlock{.text = "reply"}},
  });
  request.thinking = {
      MessageThinking{
          .message = 1,
          .blocks =
              {
                  {.position = 0,
                   .value = ThinkingText{.thinking = "unsigned", .signature = ""}},
                  {.position = 0,
                   .value = ThinkingText{.thinking = "signed", .signature = "sig-1"}},
                  {.position = 1, .value = RedactedThinking{.data = "cmVk"}},
              },
      },
      // An out-of-range message index must never be dereferenced.
      MessageThinking{
          .message = 99,
          .blocks = {{.position = 0,
                      .value =
                          ThinkingText{.thinking = "stale", .signature = "sig-x"}}},
      },
  };

  const auto body = json_view(encoded_body(anthropic_config(), request));
  const auto content = body.at_pointer("/messages/3/content");
  REQUIRE(content);
  CHECK(content->to_json().text ==
        R"([{"signature":"sig-1","thinking":"signed","type":"thinking"},)"
        R"({"text":"reply","type":"text"},)"
        R"({"data":"cmVk","type":"redacted_thinking"}])");
}
