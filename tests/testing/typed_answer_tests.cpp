// Typed turns end to end: the real worker, provider encoders and decoders, turn
// machine, pump, and HTTP transport, against a scripted server. Like the rest of
// this suite it reaches harness-cpp through the installed public surface alone.
#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using harnesscpp::ErrorCategory;
using harnesscpp::ProviderDialect;
using harnesscpp::test_support::anthropic_text_stream;
using harnesscpp::test_support::anthropic_tool_stream;
using harnesscpp::test_support::HarnessFixture;
using harnesscpp::test_support::make_harness_fixture;
using harnesscpp::test_support::openai_text_stream;
using harnesscpp::test_support::openai_tool_stream;
using harnesscpp::test_support::pump_until;
using harnesscpp::test_support::scripted_response;
using harnesscpp::test_support::test_config;
using harnesscpp::test_support::unwrap;

namespace {

constexpr std::string_view question = "Is the moon made of cheese?";
constexpr std::string_view valid_answer =
    R"({"supported":false,"reason":"It is rock.","confidence":4})";
constexpr std::string_view canonical_answer =
    R"({"confidence":4,"reason":"It is rock.","supported":false})";

struct LookupArguments {
  std::string topic{};
};

// How many times known_reason() has run, so a test can count the validations.
std::size_t reason_checks = 0;

[[nodiscard]] schemacpp::Status known_reason(const std::string& reason) {
  ++reason_checks;
  if (reason == "It is rock.") {
    return {};
  }
  return schemacpp::fail("must cite the almanac", "no almanac entry matches");
}

struct Verdict {
  [[= schemacpp::description{"Is the claim true?"}]] bool supported;
  [[= schemacpp::check<&known_reason>]] std::string reason;
  [[= schemacpp::range{.min = 1, .max = 5}]] std::int32_t confidence;
};

[[nodiscard]] harnesscpp::Config config_for(const ProviderDialect dialect) {
  auto config = test_config();
  config.dialect = dialect;
  config.sampling.max_tokens = 256;
  return config;
}

// A fixture whose server gives each text as one complete reply.
[[nodiscard]] HarnessFixture replying(const ProviderDialect dialect,
                                      const std::vector<std::string_view>& texts) {
  std::vector<harnesscpp::testing::ScriptedResponse> responses;
  for (const auto text : texts) {
    responses.push_back(scripted_response(dialect == ProviderDialect::anthropic
                                              ? anthropic_text_stream(text)
                                              : openai_text_stream(text)));
  }
  return make_harness_fixture(config_for(dialect), std::move(responses));
}

void add_lookup(HarnessFixture& fixture) {
  REQUIRE(fixture.harness.tools().add<LookupArguments>(
      {.name = "lookup", .description = "Look a topic up"},
      [](LookupArguments arguments) { return "notes on " + arguments.topic; }));
}

[[nodiscard]] schemacpp::JsonView body(const HarnessFixture& fixture,
                                       const std::size_t request) {
  const auto requests = fixture.server.requests();
  REQUIRE(request < requests.size());
  return unwrap(harnesscpp::Result<schemacpp::JsonView>{
      schemacpp::JsonView::parse(requests[request].body).value()});
}

[[nodiscard]] std::string canonical(const std::string_view json) {
  const auto view = schemacpp::JsonView::parse(json);
  REQUIRE(view);
  return view->to_json().text;
}

[[nodiscard]] std::string text_at(const schemacpp::JsonView& value,
                                  const std::string_view pointer) {
  const auto found = value.at_pointer(pointer);
  REQUIRE(found);
  REQUIRE(found->string());
  return std::string{*found->string()};
}

// What an OpenAI-compatible server's request adds to its last message, because the
// server itself may not show the model the schema.
[[nodiscard]] std::string shown_schema() {
  return "\n\nReply with only a JSON object, without any other text or a code fence. "
         "It "
         "must match this JSON Schema:\n" +
         std::string{schemacpp::input_schema_v<Verdict>};
}

// A typed turn commits its question and its answer as plain text, so any later
// request is valid whatever tools it offers.
void check_committed_answer(const harnesscpp::Conversation& conversation) {
  REQUIRE(conversation.message_count() == 2);
  const auto& reply = conversation.messages().back();
  CHECK(reply.role == harnesscpp::Role::assistant);
  REQUIRE(reply.content.size() == 1);
  CHECK(std::get<harnesscpp::TextBlock>(reply.content.front()).text ==
        canonical_answer);
}

} // namespace

TEST_CASE("Claude is asked for the answer's schema beside the tools") {
  auto fixture = make_harness_fixture(
      config_for(ProviderDialect::anthropic),
      {scripted_response(anthropic_tool_stream(
           {{.id = "toolu_1", .name = "lookup", .arguments = R"({"topic":"moon"})"}})),
       scripted_response(anthropic_text_stream(valid_answer)),
       scripted_response(anthropic_text_stream("Anything else?"))});
  add_lookup(fixture);

  const auto answered =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));

  CHECK_FALSE(answered.value.supported);
  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.value.confidence == 4);
  CHECK(answered.completion.text.empty());
  REQUIRE(answered.completion.structured);
  CHECK(answered.completion.structured->text == canonical_answer);
  CHECK(answered.completion.answer_attempt_count == 1);
  CHECK(answered.completion.tool_call_count == 1);
  CHECK(body(fixture, 0).to_json().text ==
        canonical(
            R"({"model":"test-model","max_tokens":256,"stream":true,
              "messages":[{"role":"user","content":[{"type":"text","text":"Is the moon made of cheese?"}]}],
              "tools":[{"name":"lookup","description":"Look a topic up","input_schema":
                {"type":"object","properties":{"topic":{"type":"string","default":""}},"required":[],"additionalProperties":false}}],
              "output_config":{"format":{"type":"json_schema","schema":
                {"type":"object","additionalProperties":false,"required":["supported","reason","confidence"],"properties":{
                  "supported":{"type":"boolean","description":"Is the claim true?"},
                  "reason":{"type":"string"},
                  "confidence":{"type":"integer","description":"Must be at most 5. Must be at least 1."}}}}}})"));
  // Every request of the turn carries the format, and the next plain turn does not.
  CHECK(body(fixture, 1).find("output_config"));
  CHECK(body(fixture, 1).find("tools"));
  static_cast<void>(
      unwrap(fixture.harness.send_and_wait(fixture.conversation, "Thanks.")));
  CHECK_FALSE(body(fixture, 2).find("output_config"));
  CHECK(text_at(body(fixture, 2), "/messages/3/content/0/text") == canonical_answer);
}

TEST_CASE("an OpenAI-compatible server without tools is asked for the answer at once") {
  auto fixture =
      replying(ProviderDialect::openai_compatible, {valid_answer, "Anything else?"});

  static_cast<void>(unwrap(fixture.harness.send_and_wait_structured(
      fixture.conversation, std::string{question}, [] {
        auto format = harnesscpp::response_format<Verdict>();
        format.name = "verdict";
        format.description = "The final verdict";
        return format;
      }())));

  CHECK(
      body(fixture, 0).to_json().text ==
      canonical(
          R"({"model":"test-model","max_tokens":256,"stream":true,"stream_options":{"include_usage":true},
              "messages":[{"role":"user","content":)" +
          schemacpp::escape_json_string(std::string{question} + shown_schema()) +
          R"(}],
              "response_format":{"type":"json_schema","json_schema":{"name":"verdict","description":"The final verdict","schema":
                {"type":"object","additionalProperties":false,"required":["supported","reason","confidence"],"properties":{
                  "supported":{"type":"boolean","description":"Is the claim true?"},
                  "reason":{"type":"string"},
                  "confidence":{"type":"integer","minimum":1,"maximum":5}}}}}})"));
  check_committed_answer(fixture.conversation);
  CHECK(std::get<harnesscpp::TextBlock>(
            fixture.conversation.messages().front().content.front())
            .text == question);

  // The answered history survives persistence and replays as text.
  auto restored = unwrap(
      harnesscpp::Conversation::from_json(unwrap(fixture.conversation.to_json())));
  check_committed_answer(restored);
  static_cast<void>(unwrap(fixture.harness.send_and_wait(restored, "Thanks.")));
  CHECK_FALSE(body(fixture, 1).find("response_format"));
  CHECK(text_at(body(fixture, 1), "/messages/1/content") == canonical_answer);
}

TEST_CASE("an OpenAI-compatible server is asked for the answer's schema beside tools") {
  auto fixture = make_harness_fixture(
      config_for(ProviderDialect::openai_compatible),
      {scripted_response(openai_tool_stream(
           {{.id = "call_1", .name = "lookup", .arguments = R"({"topic":"moon"})"}})),
       scripted_response(openai_text_stream(valid_answer))});
  add_lookup(fixture);

  // The untyped callbacks can ask for text, but a typed turn has none to show.
  std::string streamed;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  auto turn = unwrap(fixture.harness.send_structured(
      fixture.conversation, std::string{question},
      harnesscpp::response_format<Verdict>(),
      {.on_text_delta = [&](const std::string_view text) { streamed += text; },
       .on_finished = [&](auto result) { finished = std::move(result); }}));
  REQUIRE(pump_until(fixture.harness, [&] { return turn.finished(); }));

  REQUIRE(finished);
  REQUIRE(*finished);
  CHECK(streamed.empty());
  CHECK((*finished)->attempt_count == 2);
  CHECK((*finished)->tool_round_count == 1);
  CHECK((*finished)->answer_attempt_count == 1);
  REQUIRE(fixture.server.requests().size() == 2);
  for (const std::size_t request : {0, 1}) {
    CHECK(body(fixture, request).find("tools"));
    CHECK_FALSE(body(fixture, request).find("tool_choice"));
    CHECK(body(fixture, request).find("response_format"));
  }
  CHECK(body(fixture, 1).find("messages")->size() == 3);
  CHECK(fixture.conversation.message_count() == 4);
}

TEST_CASE("a deferred answer request cannot invoke a registered tool") {
  auto config = config_for(ProviderDialect::openai_compatible);
  config.defer_answer_format = true;
  const bool unexpected_call = GENERATE(false, true);
  auto fixture = make_harness_fixture(
      config,
      {scripted_response(openai_text_stream("discard this draft")),
       scripted_response(
           unexpected_call ? openai_tool_stream({{.id = "call_1",
                                                  .name = "lookup",
                                                  .arguments = R"({"topic":"moon"})"}})
                           : openai_text_stream(valid_answer))});
  bool ran = false;
  REQUIRE(fixture.harness.tools().add<LookupArguments>({.name = "lookup"},
                                                       [&ran](LookupArguments) {
                                                         ran = true;
                                                         return 1;
                                                       }));

  const auto result =
      fixture.harness.ask<Verdict>(fixture.conversation, std::string{question});

  CHECK_FALSE(ran);
  REQUIRE(fixture.server.requests().size() == 2);
  CHECK(body(fixture, 0).find("tools"));
  CHECK_FALSE(body(fixture, 0).find("response_format"));
  CHECK_FALSE(body(fixture, 1).find("tools"));
  CHECK(body(fixture, 1).find("response_format"));
  CHECK(body(fixture, 1).find("messages")->size() == 1);
  if (unexpected_call) {
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::protocol);
    CHECK(fixture.conversation.empty());
  } else {
    REQUIRE(result);
    CHECK(result->completion.answer_attempt_count == 1);
    check_committed_answer(fixture.conversation);
  }
}

TEST_CASE("a rejected answer goes back with its reasons and the schema") {
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  auto fixture =
      replying(dialect, {R"({"supported":false,"reason":"cheese","confidence":9})",
                         "```json\n{}\n```", valid_answer});
  reason_checks = 0;

  const auto answered =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));

  CHECK(answered.completion.answer_attempt_count == 3);
  CHECK(answered.completion.tool_round_count == 2);
  const auto last = body(fixture, 2);
  REQUIRE(last.find("messages")->size() == 5);
  const std::string_view text =
      dialect == ProviderDialect::anthropic ? "/content/0/text" : "/content";
  CHECK(text_at(last, "/messages/1" + std::string{text}) ==
        R"({"supported":false,"reason":"cheese","confidence":9})");
  // Both problems at once, and not the validator's host text. The schema is the
  // host's own, which names the bounds Claude's form cannot.
  CHECK(text_at(last, "/messages/2" + std::string{text}) ==
        "That answer was rejected: $.reason must cite the almanac\n"
        "$.confidence must be at most 5\n\n"
        "Reply with only the corrected JSON object, without any other text or a code "
        "fence. It must match this JSON Schema:\n" +
            std::string{schemacpp::input_schema_v<Verdict>});
  // It quotes the schema already, so the request that ends with it adds none.
  CHECK(text_at(body(fixture, 1), "/messages/2" + std::string{text}) ==
        text_at(last, "/messages/2" + std::string{text}));
  CHECK(text_at(last, "/messages/4" + std::string{text})
            .starts_with("That answer was rejected: the reply is not one JSON object"));
  // One check for each decodable candidate, and none to return the value: the history
  // is committed by then, and a validator that reads host state must not get a second
  // chance to refuse it.
  CHECK(reason_checks == 2);
  check_committed_answer(fixture.conversation);
}

TEST_CASE("send<T> delivers the value its validator accepted, or the turn's error") {
  auto config = config_for(ProviderDialect::anthropic);
  config.max_tool_rounds = 1;
  auto fixture = make_harness_fixture(
      config, {scripted_response(anthropic_text_stream(valid_answer)),
               scripted_response(anthropic_text_stream("Yes.")),
               scripted_response(anthropic_text_stream("No."))});
  reason_checks = 0;
  const auto send = [&] {
    std::optional<harnesscpp::Result<harnesscpp::Answered<Verdict>>> finished;
    auto turn = unwrap(fixture.harness.send<Verdict>(
        fixture.conversation, std::string{question},
        {.on_finished = [&](auto result) { finished = std::move(result); }}));
    REQUIRE(pump_until(fixture.harness, [&] { return turn.finished(); }));
    REQUIRE(finished);
    return std::move(*finished);
  };

  const auto accepted = send();
  REQUIRE(accepted);
  CHECK(accepted->value.reason == "It is rock.");
  CHECK(reason_checks == 1);

  const auto failed = send();
  REQUIRE_FALSE(failed);
  CHECK(failed.error().category == ErrorCategory::max_tool_rounds);
  CHECK(fixture.conversation.message_count() == 2);
}

TEST_CASE("a typed turn at its tool-call limit goes on to its answer") {
  const bool anthropic = GENERATE(true, false);
  auto config = config_for(anthropic ? ProviderDialect::anthropic
                                     : ProviderDialect::openai_compatible);
  config.max_tool_calls_per_turn = 1;
  constexpr harnesscpp::testing::ToolUseBlock first{
      .id = "a", .name = "lookup", .arguments = R"({"topic":"moon"})"};
  constexpr harnesscpp::testing::ToolUseBlock second{
      .id = "b", .name = "lookup", .arguments = R"({"topic":"rock"})"};
  auto fixture = make_harness_fixture(
      config, {scripted_response(anthropic ? anthropic_tool_stream({first, second})
                                           : openai_tool_stream({first, second})),
               scripted_response(anthropic ? anthropic_text_stream(valid_answer)
                                           : openai_text_stream(valid_answer))});
  add_lookup(fixture);

  const auto answered =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));

  CHECK(answered.completion.rejected_tool_call_count == 1);
  REQUIRE(fixture.server.requests().size() == 2);
  const auto last = body(fixture, 1);
  if (anthropic) {
    CHECK(last.find("tool_choice")->to_json().text == R"({"type":"none"})");
    CHECK(last.find("output_config"));
  } else {
    CHECK(last.find("tools"));
    CHECK(last.find("tool_choice")->to_json().text == R"("none")");
    CHECK(last.find("response_format"));
  }
}

TEST_CASE("Claude's schema enforcement failure asks again and runs none of its calls") {
  auto fixture = make_harness_fixture(
      config_for(ProviderDialect::anthropic),
      {scripted_response(anthropic_tool_stream(
           {{.id = "toolu_1", .name = "lookup", .arguments = R"({"topic":"moon"})"}},
           "msg_failed", "schema_enforcement_failed")),
       scripted_response(anthropic_text_stream(valid_answer))});
  const bool strict_tool = GENERATE(false, true);
  bool ran = false;
  const auto lookup = [&ran](LookupArguments) {
    ran = true;
    return 1;
  };
  auto& tools = fixture.harness.tools();
  if (strict_tool) {
    REQUIRE(tools.add<LookupArguments, schemacpp::SchemaMode::strict>(
        {.name = "lookup"}, lookup));
  } else {
    REQUIRE(tools.add<LookupArguments>({.name = "lookup"}, lookup));
  }

  const auto answered =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));

  CHECK_FALSE(ran);
  CHECK(answered.completion.answer_attempt_count == (strict_tool ? 1 : 2));
  CHECK(answered.completion.tool_round_count == 1);
  CHECK(answered.completion.tool_call_count == 0);
  CHECK(body(fixture, 0).source() == body(fixture, 1).source());
  check_committed_answer(fixture.conversation);
}

TEST_CASE("a strict answer's schema is sent as it is and still validated") {
  using schemacpp::SchemaMode::strict;
  struct Code {
    [[= schemacpp::pattern{"^[a-z]+$"}]] std::string word;
    [[= schemacpp::range{.min = 1, .max = 5}]] std::int32_t count{1};
  };
  // The provider does not enforce the bound on count, so an answer that fits the schema
  // can still be wrong.
  constexpr std::string_view out_of_range = R"({"word":"moon","count":9})";
  constexpr std::string_view in_range = R"({"word":"moon","count":4})";
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  auto fixture = replying(dialect, {out_of_range, in_range});

  const auto answered = unwrap(
      fixture.harness.ask<Code, strict>(fixture.conversation, std::string{question}));

  CHECK(answered.value.count == 4);
  CHECK(answered.completion.answer_attempt_count == 2);
  const auto sent = body(fixture, 0)
                        .at_pointer(dialect == ProviderDialect::anthropic
                                        ? "/output_config/format/schema"
                                        : "/response_format/json_schema/schema");
  REQUIRE(sent);
  CHECK(sent->source() == schemacpp::input_schema_v<Code, strict>);
  CHECK(sent->source().contains(R"("pattern")"));
  if (dialect == ProviderDialect::openai_compatible) {
    CHECK(
        body(fixture, 0).at_pointer("/response_format/json_schema/strict")->boolean() ==
        true);
  }
}

TEST_CASE("a hand-written answer schema keeps its order, also in a correction") {
  constexpr std::string_view written =
      R"({ "type": "object", "required": ["why", "answer"], "additionalProperties": false,
           "properties": {"why": {"type":"string"}, "answer": {"type":"boolean"}} })";
  constexpr std::string_view compact =
      R"({"type":"object","required":["why","answer"],"additionalProperties":false,"properties":{"why":{"type":"string"},"answer":{"type":"boolean"}}})";
  auto fixture = replying(ProviderDialect::openai_compatible,
                          {"Yes.", R"({"why":"It is rock.","answer":false})"});

  static_cast<void>(unwrap(fixture.harness.send_and_wait_structured(
      fixture.conversation, std::string{question},
      {.schema = schemacpp::Json{.text = std::string{written}}})));

  const auto sent = body(fixture, 0).at_pointer("/response_format/json_schema/schema");
  REQUIRE(sent);
  CHECK(sent->source() == compact);
  CHECK(text_at(body(fixture, 1), "/messages/2/content").ends_with(compact));
}

TEST_CASE("a strict tool Claude could not call fails a plain turn without running") {
  auto fixture = make_harness_fixture(
      config_for(ProviderDialect::anthropic),
      {scripted_response(anthropic_tool_stream(
          {{.id = "toolu_1", .name = "lookup", .arguments = R"({"topic":"moon"})"}},
          "msg_failed", "schema_enforcement_failed"))});
  bool ran = false;
  REQUIRE(fixture.harness.tools().add<LookupArguments, schemacpp::SchemaMode::strict>(
      {.name = "lookup"}, [&ran](LookupArguments) {
        ran = true;
        return 1;
      }));

  const auto done =
      fixture.harness.send_and_wait(fixture.conversation, std::string{question});

  REQUIRE_FALSE(done);
  CHECK(done.error().category == ErrorCategory::protocol);
  CHECK(done.error().provider_detail == "anthropic:schema_enforcement_failed");
  CHECK_FALSE(ran);
  CHECK(fixture.conversation.empty());
  CHECK(body(fixture, 0).at_pointer("/tools/0/strict"));
}

TEST_CASE("a cut or refused answer ends the turn with its cause") {
  const auto failure = [](const std::string_view stop_reason) {
    auto fixture =
        make_harness_fixture(config_for(ProviderDialect::anthropic),
                             {scripted_response(anthropic_text_stream(
                                 valid_answer, "msg", {}, 2, 2, stop_reason))});
    const auto answered =
        fixture.harness.ask<Verdict>(fixture.conversation, std::string{question});
    REQUIRE_FALSE(answered);
    CHECK(fixture.conversation.empty());
    CHECK(fixture.server.requests().size() == 1);
    return answered.error();
  };
  const auto cut = failure("max_tokens");
  CHECK(cut.category == ErrorCategory::resource_limit);
  CHECK(cut.message ==
        "model output reached its token limit (SamplingConfig::max_tokens "
        "= 256) before finishing the answer");
  CHECK(failure("refusal").category == ErrorCategory::refused);
}

TEST_CASE("a non-strict answer schema is sent to OpenAI without strict") {
  struct Note {
    schemacpp::JsonObject metadata;
    schemacpp::JsonArray records;
    std::optional<std::string> text{};
  };
  constexpr std::string_view answer =
      R"({"metadata":{ "z":1, "a":{} },"records":[ { "n":2.50 } ]})";
  auto fixture = replying(ProviderDialect::openai_compatible,
                          {R"({"metadata":null,"records":[]})", answer});

  const auto answered =
      unwrap(fixture.harness.ask<Note>(fixture.conversation, "Get the note"));

  CHECK(answered.value.metadata.text == R"({"a":{},"z":1})");
  CHECK(answered.value.records.text == R"([{"n":2.5}])");
  const auto format = body(fixture, 0).at_pointer("/response_format/json_schema");
  REQUIRE(format);
  CHECK(format->find("name")->string() == "answer");
  CHECK_FALSE(format->find("description"));
  CHECK_FALSE(format->find("strict"));
  CHECK(format->find("schema")->to_json().text ==
        canonical(schemacpp::input_schema_v<Note>));
  CHECK(text_at(body(fixture, 1), "/messages/2/content")
            .contains("$.metadata must be an object"));
}

TEST_CASE("a repeated key is sent back for correction without its name") {
  auto fixture = replying(ProviderDialect::openai_compatible,
                          {R"({"supported":true,"supported":false})", valid_answer});

  static_cast<void>(unwrap(
      fixture.harness.ask<Verdict>(fixture.conversation, std::string{question})));

  CHECK(text_at(body(fixture, 1), "/messages/2/content")
            .starts_with("That answer was rejected: the reply is not one JSON object: "
                         "duplicate object key at line 1, column 19\n"));
}

TEST_CASE("typed answers share repeated types on request") {
  using schemacpp::SchemaMode::compact;
  struct Claim {
    bool supported;
    std::string reason;
  };
  struct Comparison {
    Claim first;
    Claim second;
  };
  auto fixture = replying(
      ProviderDialect::anthropic,
      {R"({"first":{"supported":true,"reason":"a"},"second":{"supported":false,"reason":"b"}})"});

  const auto answered = unwrap(
      fixture.harness.ask<Comparison, compact>(fixture.conversation, "Compare claims"));

  CHECK(answered.value.first.supported);
  CHECK(answered.value.second.reason == "b");
  const auto schema = body(fixture, 0).at_pointer("/output_config/format/schema");
  REQUIRE(schema);
  CHECK(schema->find("$defs")->size() == 1);
  CHECK(schema->to_json().text ==
        canonical(schemacpp::input_schema_v<Comparison, compact>));
}

TEST_CASE("Base64 bytes are described to Claude and decoded from its answer") {
  using std::byte;
  struct Attachment {
    std::vector<byte> data;
  };
  auto fixture = replying(ProviderDialect::anthropic,
                          {R"({"data":"SGl="})", R"({"data":"SGk="})"});

  const auto answered =
      unwrap(fixture.harness.ask<Attachment>(fixture.conversation, "Get the bytes"));

  CHECK(answered.value.data == std::vector{byte{'H'}, byte{'i'}});
  CHECK(text_at(body(fixture, 0),
                "/output_config/format/schema/properties/data/description") ==
        "The encoding is \"base64\".");
  CHECK(text_at(body(fixture, 1), "/messages/2/content/0/text")
            .contains("$.data must be valid base64"));
}

TEST_CASE("DecodeOptions apply to a typed answer and never change its schema") {
  constexpr std::string_view stringified =
      R"({"supported":"false","reason":"It is rock.","confidence":"4"})";
  auto fixture = replying(ProviderDialect::openai_compatible,
                          {stringified, stringified, valid_answer});
  reason_checks = 0;

  const auto coerced = unwrap(fixture.harness.ask<Verdict>(
      fixture.conversation, std::string{question}, {.coerce_scalars = true}));
  CHECK(coerced.value.confidence == 4);
  CHECK(coerced.completion.answer_attempt_count == 1);
  CHECK(reason_checks == 1);
  // The answer as the model gave it, not a re-encoding of the value.
  REQUIRE(coerced.completion.structured);
  CHECK(coerced.completion.structured->text == canonical(stringified));

  const auto strict =
      unwrap(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));
  CHECK(strict.completion.answer_attempt_count == 2);
  CHECK(body(fixture, 0).find("response_format")->to_json().text ==
        body(fixture, 1).find("response_format")->to_json().text);
}

TEST_CASE("a typed answer's validator error lists its issues") {
  auto format = harnesscpp::response_format<Verdict>();
  const auto rejected = format.validate(schemacpp::Json{
      .text = R"({"supported":true,"reason":"cheese","confidence":0})"});
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == ErrorCategory::invalid_argument);
  CHECK(rejected.error().issues.size() == 2);
  CHECK(rejected.error().model_message ==
        "$.reason must cite the almanac\n$.confidence must be at least 1");
  CHECK(rejected.error().message ==
        "$.reason no almanac entry matches\n$.confidence must be at least 1");

  std::string unknown = "{";
  for (std::size_t i = 0; i <= schemacpp::max_issues; ++i) {
    unknown += (i == 0 ? "\"key" : ",\"key") + std::to_string(i) + "\":true";
  }
  const auto truncated = format.validate({.text = unknown + "}"});
  REQUIRE_FALSE(truncated);
  CHECK(truncated.error().issues_truncated);
  CHECK(truncated.error().issues.size() == schemacpp::max_issues);
}

TEST_CASE("a response format that cannot be sent is refused before any request") {
  struct Tagged {
    std::map<std::string, std::string> tags;
  };
  const auto rejection = [](HarnessFixture& fixture,
                            harnesscpp::ResponseFormat format) {
    const auto turn = fixture.harness.send_structured(fixture.conversation, "question",
                                                      std::move(format));
    REQUIRE_FALSE(turn);
    CHECK(turn.error().category == ErrorCategory::invalid_argument);
    return turn.error().message;
  };
  const auto valid_schema = std::string{schemacpp::input_schema_v<Verdict>};
  for (const auto dialect :
       {ProviderDialect::anthropic, ProviderDialect::openai_compatible}) {
    auto fixture = replying(dialect, {valid_answer});
    for (const auto& name : {std::string{}, std::string{"my verdict"},
                             std::string{"caf\xC3\xA9"}, std::string(65, 'a')}) {
      CHECK(rejection(fixture, {.name = name, .schema = {.text = valid_schema}}) ==
            "response format name must be 1 to 64 letters, digits, '_' or '-'");
    }
    CHECK(rejection(fixture, {.schema = {.text = "[]"}}) ==
          "response format schema must be a valid JSON object");
    CHECK(rejection(fixture, {.schema = {.text = "{"}}).contains("line 1, column 2"));
    CHECK(rejection(fixture, {.schema = {.text = R"({"type":"string"})"}}) ==
          "response format schema root must describe a JSON object");
    CHECK(rejection(fixture, {.schema = {.text = "{}"}}) ==
          "response format schema root must describe a JSON object");
    // Nothing was accepted, so the Conversation is free and nothing was sent.
    CHECK(fixture.server.requests().empty());
    CHECK(fixture.harness.ask<Verdict>(fixture.conversation, std::string{question}));
  }

  auto claude = replying(ProviderDialect::anthropic, {});
  CHECK(rejection(claude, harnesscpp::response_format<Tagged>()) ==
        "response format schema at $.tags allows any key, which Claude's structured "
        "outputs cannot express; name the keys, or use an array of objects that each "
        "hold a key and a value");
  auto openai = replying(ProviderDialect::openai_compatible, {R"({"tags":{"a":"b"}})"});
  CHECK(unwrap(openai.harness.ask<Tagged>(openai.conversation, "Tag it")).value.tags ==
        std::map<std::string, std::string>{{"a", "b"}});
}

TEST_CASE("a tool call on a tool-less structured turn fails with protocol") {
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  auto fixture = make_harness_fixture(
      config_for(dialect),
      {scripted_response(
          dialect == ProviderDialect::anthropic
              ? anthropic_tool_stream({{.id = "call_1",
                                        .name = "lookup",
                                        .arguments = R"({"topic":"x"})"}})
              : openai_tool_stream({{.id = "call_1",
                                     .name = "lookup",
                                     .arguments = R"({"topic":"x"})"}}))});
  bool invoked = false;
  REQUIRE(fixture.harness.tools().add<LookupArguments>({.name = "lookup"},
                                                       [&invoked](LookupArguments) {
                                                         invoked = true;
                                                         return std::string{"nope"};
                                                       }));
  // This conversation offers no tools (empty ToolRegistry overrides Harness::tools()).
  auto conversation =
      harnesscpp::Conversation::create({.tools = harnesscpp::ToolRegistry{}});
  const auto result = fixture.harness.ask<Verdict>(conversation, std::string{question});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
  CHECK(result.error().message ==
        "model returned tool calls when no tools were available");
  CHECK_FALSE(invoked);
  CHECK(conversation.empty());
}
