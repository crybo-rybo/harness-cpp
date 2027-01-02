#include <catch2/catch_test_macros.hpp>
#include <harness/message.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <variant>
#include <vector>

static_assert(schemacpp::Encodable<harness::Message>);
static_assert(schemacpp::Decodable<harness::Message>);
static_assert(schemacpp::Encodable<harness::ContentBlock>);

TEST_CASE("the public message model round-trips through schemacpp") {
  const std::vector<harness::Message> messages{
      harness::Message{
          .role = harness::Role::user,
          .content = {harness::TextBlock{.text = "Weather in \"Paris\"?"}}},
      harness::Message{
          .role = harness::Role::assistant,
          .content =
              {
                  harness::TextBlock{.text = "Checking."},
                  harness::ToolCallBlock{
                      .id = "call-1",
                      .name = "weather",
                      .arguments = schemacpp::Json{.text = R"({"city":"Paris"})"},
                  },
              }},
      harness::Message{.role = harness::Role::user,
                       .content = {harness::ToolResultBlock{
                           .tool_call_id = "call-1",
                           .result = schemacpp::Json{.text = R"({"high":21})"},
                           .is_error = true,
                       }}},
  };

  const auto encoded = schemacpp::encode(messages);
  REQUIRE(encoded);
  CHECK(
      encoded->text ==
      R"([{"content":[{"text":"Weather in \"Paris\"?","type":"text"}],"role":"user"},)"
      R"({"content":[{"text":"Checking.","type":"text"},{"arguments":{"city":"Paris"},)"
      R"("id":"call-1","name":"weather","type":"tool_call"}],"role":"assistant"},)"
      R"({"content":[{"is_error":true,"result":{"high":21},"tool_call_id":"call-1",)"
      R"("type":"tool_result"}],"role":"user"}])");

  const auto decoded = schemacpp::decode<std::vector<harness::Message>>(*encoded);
  REQUIRE(decoded);
  REQUIRE(decoded->size() == 3);
  CHECK((*decoded)[0].role == harness::Role::user);
  CHECK(std::get<harness::TextBlock>((*decoded)[0].content[0]).text ==
        "Weather in \"Paris\"?");
  const auto& call = std::get<harness::ToolCallBlock>((*decoded)[1].content[1]);
  CHECK(call.id == "call-1");
  CHECK(call.name == "weather");
  CHECK(call.arguments.text == R"({"city":"Paris"})");
  const auto& result = std::get<harness::ToolResultBlock>((*decoded)[2].content[0]);
  CHECK(result.tool_call_id == "call-1");
  CHECK(result.result.text == R"({"high":21})");
  CHECK(result.is_error);

  const auto reencoded = schemacpp::encode(*decoded);
  REQUIRE(reencoded);
  CHECK(reencoded->text == encoded->text);
}
