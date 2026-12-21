#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <harnesscpp/conversation.hpp>
#include <harnesscpp/harness.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace harnesscpp::test_support;

namespace {

[[nodiscard]] harnesscpp::Config bounded_config(const std::size_t conversation_bytes) {
  auto config = test_config();
  config.limits.max_conversation_bytes = conversation_bytes;
  return config;
}

// No test pumps these turns, so they stay pending and need no server.
[[nodiscard]] harnesscpp::Result<harnesscpp::Harness>
idle_harness(const std::size_t conversation_bytes = 1024) {
  return harnesscpp::Harness::create(bounded_config(conversation_bytes));
}

// anthropic_text_stream with a bare content block ahead of the real one: the
// shape the API sends when a message opens a text block it never fills. Each
// block is started and stopped before the next one begins, as the decoder
// requires.
[[nodiscard]] std::string leading_empty_text_stream(const std::string_view text) {
  auto stream = std::string{"event: message_start\ndata: "};
  stream += R"({"type":"message_start","message":{"id":"msg_empty_lead",)";
  stream += R"("type":"message","role":"assistant","content":[],)";
  stream += R"("model":"test-model","stop_reason":null,)";
  stream += R"("usage":{"input_tokens":2,"output_tokens":0}}})";
  stream += "\n\nevent: content_block_start\ndata: ";
  stream += R"({"type":"content_block_start","index":0,)";
  stream += R"("content_block":{"type":"text","text":""}})";
  stream += "\n\nevent: content_block_stop\ndata: ";
  stream += R"({"type":"content_block_stop","index":0})";
  stream += "\n\nevent: content_block_start\ndata: ";
  stream += R"({"type":"content_block_start","index":1,)";
  stream += R"("content_block":{"type":"text","text":""}})";
  stream += "\n\nevent: content_block_delta\ndata: ";
  stream += R"({"type":"content_block_delta","index":1,)";
  stream += R"("delta":{"type":"text_delta","text":")";
  stream += text;
  stream += R"("}})";
  stream += "\n\nevent: content_block_stop\ndata: ";
  stream += R"({"type":"content_block_stop","index":1})";
  stream += "\n\nevent: message_delta\ndata: ";
  stream += R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},)";
  stream += R"("usage":{"output_tokens":2}})";
  stream += "\n\nevent: message_stop\ndata: ";
  stream += R"({"type":"message_stop"})";
  stream += "\n\n";
  return stream;
}

void check_same_text_messages(const std::vector<harnesscpp::Message>& restored,
                              const std::vector<harnesscpp::Message>& original) {
  REQUIRE(restored.size() == original.size());
  for (std::size_t index = 0; index < original.size(); ++index) {
    CHECK(restored[index].role == original[index].role);
    const auto& expected_blocks = original[index].content;
    const auto& actual_blocks = restored[index].content;
    REQUIRE(actual_blocks.size() == expected_blocks.size());
    for (std::size_t block = 0; block < expected_blocks.size(); ++block) {
      const auto* expected =
          std::get_if<harnesscpp::TextBlock>(&expected_blocks[block]);
      const auto* actual = std::get_if<harnesscpp::TextBlock>(&actual_blocks[block]);
      REQUIRE(expected != nullptr);
      REQUIRE(actual != nullptr);
      CHECK(actual->text == expected->text);
    }
  }
}

// A committed history always survives the disk boundary: to_json accepts it and
// from_json restores it block for block.
void check_round_trip(const harnesscpp::Conversation& conversation) {
  const auto document = conversation.to_json();
  REQUIRE(document);
  const auto restored = harnesscpp::Conversation::from_json(*document);
  REQUIRE(restored);
  check_same_text_messages(restored->messages(), conversation.messages());
}

} // namespace

TEST_CASE("Conversation persistence excludes busy and uncommitted turn state") {
  auto conversation = harnesscpp::Conversation::from_json(
      {.text =
           R"({"messages":[{"content":[{"text":"committed","type":"text"}],"role":"user"}],"system_prompt":"prompt","version":1})"});
  REQUIRE(conversation);
  auto committed = conversation->to_json();
  REQUIRE(committed);

  auto first_harness = idle_harness();
  REQUIRE(first_harness);
  auto pending = first_harness->send(*conversation, "not committed");
  REQUIRE(pending);

  auto while_busy = conversation->to_json();
  REQUIRE(while_busy);
  CHECK(while_busy->text == committed->text);

  auto restored = harnesscpp::Conversation::from_json(*while_busy);
  REQUIRE(restored);
  auto second_harness = idle_harness();
  REQUIRE(second_harness);
  auto accepted = second_harness->send(*restored, "accepted because restored is idle");
  REQUIRE(accepted);

  auto bounded = harnesscpp::Conversation::from_json(*committed);
  REQUIRE(bounded);
  auto bounded_harness = idle_harness(15);
  REQUIRE(bounded_harness);
  auto over_limit = bounded_harness->send(*bounded, "x");
  REQUIRE_FALSE(over_limit);
  CHECK(over_limit.error().category == harnesscpp::ErrorCategory::resource_limit);
}

TEST_CASE("a saved typed tool call replays through either provider without changing "
          "its bytes") {
  struct Batch {
    schemacpp::JsonObject metadata;
    schemacpp::JsonArray records;
  };
  struct Receipt {
    std::vector<std::byte> data;
  };
  auto original = make_harness_fixture(
      test_config(),
      {
          scripted_response(anthropic_tool_stream(
              {{.id = "a",
                .name = "pack",
                .arguments =
                    R"({ "records":[{"n":1.0}], "metadata":{"note":"a\nb"} })"}})),
          scripted_response(anthropic_text_stream("done")),
      });
  REQUIRE(original.harness.tools().add<Batch>({.name = "pack"}, [](Batch) {
    return Receipt{{std::byte{'H'}, std::byte{'i'}}};
  }));
  REQUIRE(original.harness.send_and_wait(original.conversation, "run"));
  const auto saved = unwrap(original.conversation.to_json());
  constexpr std::string_view arguments =
      R"({"metadata":{"note":"a\nb"},"records":[{"n":1}]})";
  constexpr std::string_view result = R"({"data":"SGk="})";
  CHECK(
      saved.text ==
      R"({"messages":[{"content":[{"text":"run","type":"text"}],"role":"user"},)"
      R"({"content":[{"arguments":{"metadata":{"note":"a\nb"},"records":[{"n":1}]},"id":"a","name":"pack","type":"tool_call"}],"role":"assistant"},)"
      R"({"content":[{"is_error":false,"result":{"data":"SGk="},"tool_call_id":"a","type":"tool_result"}],"role":"user"},)"
      R"({"content":[{"text":"done","type":"text"}],"role":"assistant"}],"system_prompt":"","version":1})");

  // "run", ID "a", "pack", ID "a", the error flag and "done".
  constexpr auto fixed_bytes = 3 + 1 + 4 + 1 + sizeof(bool) + 4;
  constexpr auto bytes = fixed_bytes + arguments.size() + result.size();
  for (const auto dialect : {harnesscpp::ProviderDialect::anthropic,
                             harnesscpp::ProviderDialect::openai_compatible}) {
    auto restored = unwrap(harnesscpp::Conversation::from_json(saved));
    CHECK(unwrap(restored.to_json()).text == saved.text);
    const bool anthropic = dialect == harnesscpp::ProviderDialect::anthropic;
    auto config = bounded_config(bytes + 3); // "?" and "ok" fit exactly.
    config.dialect = dialect;
    auto replay = make_harness_fixture(
        config, {scripted_response(anthropic ? anthropic_text_stream("ok")
                                             : openai_text_stream("ok"))});
    REQUIRE(replay.harness.send_and_wait(restored, "?"));
    const auto requests = replay.server.requests();
    REQUIRE(requests.size() == 1);
    const auto body = schemacpp::JsonView::parse(requests.front().body);
    REQUIRE(body);
    const auto input =
        body->at_pointer(anthropic ? "/messages/1/content/0/input"
                                   : "/messages/1/tool_calls/0/function/arguments");
    const auto output = body->at_pointer(anthropic ? "/messages/2/content/0/content"
                                                   : "/messages/2/content");
    REQUIRE(input);
    REQUIRE(output);
    if (anthropic) {
      CHECK(input->source() == arguments);
    } else {
      CHECK(input->string() == arguments);
    }
    CHECK(output->string() == result);
    const auto full = replay.harness.send(restored, "x");
    REQUIRE_FALSE(full);
    CHECK(full.error().category == harnesscpp::ErrorCategory::resource_limit);
  }
}

TEST_CASE("tool results nested too deeply to save become error results") {
  // Saving embeds a tool result five levels down; the limit leaves room for it.
  constexpr auto limit = schemacpp::max_json_depth - 5;
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(anthropic_tool_stream(
                          {{.id = "a", .name = "fits", .arguments = "{}"}})),
                      scripted_response(anthropic_tool_stream(
                          {{.id = "b", .name = "deep", .arguments = "{}"}})),
                      scripted_response(anthropic_text_stream("done"))});
  const auto nested = [](const std::size_t depth) {
    return std::string(depth, '[') + std::string(depth, ']');
  };
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "fits", .input_schema = {.text = "{}"}}, static_handler(nested(limit))));
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "deep", .input_schema = {.text = "{}"}},
      static_handler(nested(limit + 1))));
  REQUIRE(fixture.harness.send_and_wait(fixture.conversation, "run"));

  const auto saved = unwrap(fixture.conversation.to_json());
  const auto restored = unwrap(harnesscpp::Conversation::from_json(saved));
  CHECK(unwrap(restored.to_json()).text == saved.text);

  REQUIRE(fixture.conversation.message_count() == 6);
  const auto& fits_result = std::get<harnesscpp::ToolResultBlock>(
      fixture.conversation.messages()[2].content[0]);
  CHECK_FALSE(fits_result.is_error);
  CHECK(fits_result.result.text == nested(limit));
  const auto& deep_result = std::get<harnesscpp::ToolResultBlock>(
      fixture.conversation.messages()[4].content[0]);
  CHECK(deep_result.is_error);
  CHECK(deep_result.result.text ==
        R"({"error":"tool handler returned JSON nested too deeply"})");
}

TEST_CASE("an empty text block never reaches the committed Anthropic history") {
  auto fixture = make_harness_fixture(
      test_config(), {scripted_response(leading_empty_text_stream("answered"))});

  const auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "empty block first");

  REQUIRE(completion);
  CHECK(completion->text == "answered");
  REQUIRE(fixture.conversation.message_count() == 2);
  const auto& assistant = fixture.conversation.messages().back();
  REQUIRE(assistant.content.size() == 1);
  CHECK(std::get<harnesscpp::TextBlock>(assistant.content.front()).text == "answered");
  check_round_trip(fixture.conversation);
}
