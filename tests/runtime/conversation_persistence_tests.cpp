#include <catch2/catch_test_macros.hpp>
#include <harnesscpp/conversation.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

[[nodiscard]] std::string document(const std::string_view messages,
                                   const std::string_view prompt = "\"\"",
                                   const std::string_view version = "1") {
  return "{\"messages\":" + std::string{messages} +
         ",\"system_prompt\":" + std::string{prompt} +
         ",\"version\":" + std::string{version} + "}";
}

void require_invalid_document(const std::string_view input) {
  auto conversation =
      harnesscpp::Conversation::from_json(schemacpp::Json{.text = std::string{input}});
  REQUIRE_FALSE(conversation);
  CHECK(conversation.error().category == harnesscpp::ErrorCategory::invalid_config);
}

} // namespace

TEST_CASE("Conversation::create keeps any system prompt and saves it") {
  const std::vector<std::string> prompts{
      "",
      "Guide\ncarefully.\nAcross lines.",
      "Répondez en français — with emoji \xF0\x9F\x8E\xB2 and \xE2\x9C\x93.",
      std::string(1024UL * 1024UL, 'p'),
  };

  for (const auto& prompt : prompts) {
    auto created = harnesscpp::Conversation::create({.system_prompt = prompt});
    CHECK(created.config().system_prompt == prompt);
    CHECK(created.empty());
    CHECK(created.message_count() == 0);

    const auto encoded = created.to_json();
    REQUIRE(encoded);
    auto restored = harnesscpp::Conversation::from_json(*encoded);
    REQUIRE(restored);
    CHECK(restored->config().system_prompt == prompt);
    CHECK(restored->empty());
    CHECK(restored->message_count() == 0);

    const auto round_tripped = restored->to_json();
    REQUIRE(round_tripped);
    CHECK(round_tripped->text == encoded->text);
  }
}

TEST_CASE("Conversation persistence uses a canonical versioned document") {
  // The model, sampling and tools are the host's settings, not history.
  auto created = harnesscpp::Conversation::create({
      .model = "model",
      .sampling = harnesscpp::SamplingConfig{.temperature = 0.5},
      .tools = harnesscpp::ToolRegistry{},
  });
  auto empty = created.to_json();
  REQUIRE(empty);
  CHECK(empty->text == R"({"messages":[],"system_prompt":"","version":1})");

  const std::string input = R"({
    "version": 1,
    "system_prompt": "Guide\ncarefully.",
    "messages": [
      {"role":"user","content":[{"type":"text","text":"Question"}]},
      {"content":[{"name":"lookup","type":"tool_call",
                   "arguments":{"z":2,"a":1},"id":"call-1"}],
       "role":"assistant"},
      {"role":"user","content":[{"result":{"z":null,"a":[true,3]},
         "type":"tool_result","tool_call_id":"call-1","is_error":false}]},
      {"role":"assistant","content":[{"type":"text","text":"Answer"}]}
    ]
  })";
  auto restored = harnesscpp::Conversation::from_json({.text = input});
  REQUIRE(restored);
  CHECK_FALSE(restored->empty());
  CHECK(restored->message_count() == 4);

  auto encoded = restored->to_json();
  REQUIRE(encoded);
  CHECK(
      encoded->text ==
      R"({"messages":[{"content":[{"text":"Question","type":"text"}],"role":"user"},{"content":[{"arguments":{"a":1,"z":2},"id":"call-1","name":"lookup","type":"tool_call"}],"role":"assistant"},{"content":[{"is_error":false,"result":{"a":[true,3],"z":null},"tool_call_id":"call-1","type":"tool_result"}],"role":"user"},{"content":[{"text":"Answer","type":"text"}],"role":"assistant"}],"system_prompt":"Guide\ncarefully.","version":1})");

  auto round_trip = harnesscpp::Conversation::from_json(*encoded);
  REQUIRE(round_trip);
  auto reencoded = round_trip->to_json();
  REQUIRE(reencoded);
  CHECK(reencoded->text == encoded->text);
}

TEST_CASE(
    "restored Conversation history is readable through the public message model") {
  const std::string input = R"({
    "version": 1,
    "system_prompt": "Guide carefully.",
    "messages": [
      {"role":"user","content":[{"type":"text","text":"Question"}]},
      {"content":[{"name":"lookup","type":"tool_call",
                   "arguments":{ "z": 2, "a": 0, "a": 1 },"id":"call-1"}],
       "role":"assistant"},
      {"role":"user","content":[{"result":{"z": 2, "a": false, "a": true},
         "type":"tool_result","tool_call_id":"call-1","is_error":true}]},
      {"role":"assistant","content":[{"type":"text","text":"Answer"}]}
    ]
  })";
  const auto restored = harnesscpp::Conversation::from_json({.text = input});
  REQUIRE(restored);
  CHECK(restored->config().system_prompt == "Guide carefully.");
  CHECK_FALSE(restored->busy());

  const auto& messages = restored->messages();
  REQUIRE(messages.size() == 4);
  CHECK(messages.size() == restored->message_count());
  CHECK(messages[0].role == harnesscpp::Role::user);
  CHECK(messages[1].role == harnesscpp::Role::assistant);
  CHECK(messages[2].role == harnesscpp::Role::user);
  CHECK(messages[3].role == harnesscpp::Role::assistant);

  REQUIRE(messages[0].content.size() == 1);
  const auto* question =
      std::get_if<harnesscpp::TextBlock>(&messages[0].content.front());
  REQUIRE(question != nullptr);
  CHECK(question->text == "Question");

  REQUIRE(messages[1].content.size() == 1);
  const auto* call =
      std::get_if<harnesscpp::ToolCallBlock>(&messages[1].content.front());
  REQUIRE(call != nullptr);
  CHECK(call->id == "call-1");
  CHECK(call->name == "lookup");
  CHECK(call->arguments.text == R"({"a":1,"z":2})");

  REQUIRE(messages[2].content.size() == 1);
  const auto* result =
      std::get_if<harnesscpp::ToolResultBlock>(&messages[2].content.front());
  REQUIRE(result != nullptr);
  CHECK(result->tool_call_id == "call-1");
  CHECK(result->result.text == R"({"a":true,"z":2})");
  CHECK(result->is_error);

  REQUIRE(messages[3].content.size() == 1);
  const auto* answer = std::get_if<harnesscpp::TextBlock>(&messages[3].content.front());
  REQUIRE(answer != nullptr);
  CHECK(answer->text == "Answer");
}

TEST_CASE("Conversation persistence rejects malformed document structure") {
  const std::vector<std::string> invalid{
      "",
      "{",
      "[]",
      R"({"messages":[],"system_prompt":"","version":1,"extra":true})",
      R"({"messages":[],"system_prompt":"","revision":1})",
      R"({"messages":[],"version":1})",
      R"({"messages":[],"system_prompt":"","version":1.0})",
      R"({"messages":{},"system_prompt":"","version":1})",
      document("[null]"),
      document(R"([{"content":[],"role":"user"}])"),
      document(R"([{"content":{},"role":"user"}])"),
      document(R"([{"content":[{"text":"x","type":"text"}],"role":0}])"),
      document(R"([{"content":[],"role":"user","extra":0}])"),
      document(R"([{"content":[null],"role":"user"}])"),
      document(R"([{"content":[{"text":"x"}],"role":"user"}])"),
      document(R"([{"content":[{"type":"unknown"}],"role":"user"}])"),
      document(R"([{"content":[{"text":"","type":"text"}],"role":"user"}])"),
      document(R"([{"content":[{"text":"x","type":"text","extra":0}],"role":"user"}])"),
  };
  for (const auto& value : invalid) {
    CAPTURE(value);
    require_invalid_document(value);
  }
}

TEST_CASE("Conversation persistence enforces tool block roles and shapes") {
  const std::vector<std::string> invalid{
      document(
          R"([{"content":[{"arguments":{},"extra":0,"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
      document(
          R"([{"content":[{"arguments":{},"id":0,"name":"tool","type":"tool_call"}],"role":"assistant"}])"),
      document(
          R"([{"content":[{"arguments":{},"id":"id","name":"","type":"tool_call"}],"role":"assistant"}])"),
      document(
          R"([{"content":[{"arguments":{},"id":"id","name":0,"type":"tool_call"}],"role":"assistant"}])"),
      document(
          R"([{"content":[{"is_error":false,"result":null,"tool_call_id":"id","type":"tool_result"}],"role":"assistant"}])"),
      document(
          R"([{"content":[{"is_error":false,"result":null,"tool_call_id":"","type":"tool_result"}],"role":"user"}])"),
      document(
          R"([{"content":[{"is_error":false,"result":null,"tool_call_id":0,"type":"tool_result"}],"role":"user"}])"),
  };
  for (const auto& value : invalid) {
    CAPTURE(value);
    require_invalid_document(value);
  }
}

TEST_CASE("Conversation::from_json reports which part of the document it rejected") {
  const std::vector<std::pair<std::string, std::string_view>> cases{
      {R"({"messages":[],"system_prompt" "","version":1})",
       "Conversation document: JSON text is not valid: expected ':' at line 1, column "
       "32"},
      {R"({"messages":[],"system_prompt":"","version":-1})",
       "Conversation document at $.version must be at least 0"},
      {R"({"messages":[],"system_prompt":"","version":2})",
       "Conversation document version is not supported"},
      // The version is read first, so another version's shape is not reported.
      {R"({"messages":{},"version":2})",
       "Conversation document version is not supported"},
      {document(
           R"([{"content":[{"arguments":null,"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])",
           R"("")", "2"),
       "Conversation document version is not supported"},
      {R"({"messages":[],"system_prompt":0,"version":1})",
       "Conversation document at $.system_prompt must be a string"},
      {document(R"([{"content":[],"role":"system"}])"),
       "Conversation document at $.messages[0].role is not a declared enumerator; "
       "must be one of: user, assistant"},
      {document(
           R"([{"content":[{"arguments":{},"id":"","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
       "Tool-call block field 'id' must not be empty"},
      {document(
           R"([{"content":[{"is_error":0,"result":null,"tool_call_id":"id","type":"tool_result"}],"role":"user"}])"),
       "Conversation document at $.messages[0].content[0].is_error must be a boolean"},
      {document(
           R"([{"content":[{"is_error":false,"tool_call_id":"id","type":"tool_result"}],"role":"user"}])"),
       "Conversation document at $.messages[0].content[0].result is a required member"},
      {document(
           R"([{"content":[{"result":null,"tool_call_id":"id","type":"tool_result"}],"role":"user"}])"),
       "Conversation document at $.messages[0].content[0].is_error is a required "
       "member"},
      {document(R"([{"content":[{"text":"x","type":"text"}]}])"),
       "Conversation document at $.messages[0].role is a required member"},
      {document(
           R"([{"content":[{"arguments":{},"id":"id","name":"tool","type":"tool_call"}],"role":"user"}])"),
       "Tool-call blocks require the assistant role"},
      {document(
           R"([{"content":[{"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
       "Conversation document at $.messages[0].content[0].arguments is a required "
       "member"},
      {document(
           R"([{"content":[{"arguments":null,"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
       "Tool-call block field 'arguments' must be an object"},
      {document(
           R"([{"content":[{"arguments":1,"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
       "Tool-call block field 'arguments' must be an object"},
      {document(
           R"([{"content":[{"arguments":[],"id":"id","name":"tool","type":"tool_call"}],"role":"assistant"}])"),
       "Tool-call block field 'arguments' must be an object"},
  };
  for (const auto& [input, message] : cases) {
    CAPTURE(input);
    const auto conversation =
        harnesscpp::Conversation::from_json(schemacpp::Json{.text = input});
    REQUIRE_FALSE(conversation);
    CHECK(conversation.error().category == harnesscpp::ErrorCategory::invalid_config);
    CHECK(conversation.error().message == message);
  }
}

TEST_CASE("a moved-from Conversation reports an empty history and does not encode") {
  auto source = harnesscpp::Conversation::create();
  auto active = std::move(source);

  CHECK(source.empty());
  CHECK(source.message_count() == 0);
  CHECK(source.messages().empty());
  CHECK(source.turn_count() == 0);
  CHECK(source.payload_bytes() == 0);
  source.keep_last_turns(0);
  CHECK_FALSE(source.busy());
  const auto encoded = source.to_json();
  REQUIRE_FALSE(encoded);
  CHECK(encoded.error().category == harnesscpp::ErrorCategory::invalid_state);
  CHECK(active.empty());
  CHECK(active.message_count() == 0);
  CHECK(active.messages().empty());
  CHECK_FALSE(active.busy());
}

TEST_CASE("Conversation::from_json rejects a document truncated after a token") {
  // A snapshot cut after a complete token is still a broken snapshot: a prefix
  // that stops inside a container must never read as a whole document.
  const auto complete =
      document(R"([{"role":"user","content":[{"type":"text","text":"hi"}]}])");
  REQUIRE(harnesscpp::Conversation::from_json(schemacpp::Json{.text = complete}));

  require_invalid_document(complete.substr(0, complete.size() - 1));
  require_invalid_document(R"({"messages":[],"system_prompt":"","version":1)");
}

TEST_CASE("version 1 allows any result root within the document depth limit") {
  const auto with_result = [](const std::string& value) {
    return document(R"([{"content":[{"is_error":false,"result":)" + value +
                    R"(,"tool_call_id":"a","type":"tool_result"}],"role":"user"}])");
  };
  // The document, messages, message, content and block occupy five levels.
  constexpr auto depth = schemacpp::max_json_depth - 5;
  const auto deepest = std::string(depth, '[') + std::string(depth, ']');
  for (const auto& value : std::vector<std::string>{R"([{"data":"SGk="}])", R"("SGk=")",
                                                    "42", "false", "null", deepest}) {
    CAPTURE(value);
    const auto input = with_result(value);
    auto restored = harnesscpp::Conversation::from_json({.text = input});
    REQUIRE(restored);
    const auto saved = restored->to_json();
    REQUIRE(saved);
    CHECK(saved->text == input);
  }
  require_invalid_document(with_result("[" + deepest + "]"));
  require_invalid_document(with_result(R"({"data":})"));
}

TEST_CASE("a history ending in tool results round-trips through persistence") {
  // The shape ToolRoundLimitPolicy::complete commits when the stopping response
  // carried no text: the last committed message is the user message holding the
  // previous round's results.
  const std::string input = R"({
    "version": 1,
    "system_prompt": "",
    "messages": [
      {"role":"user","content":[{"type":"text","text":"Question"}]},
      {"role":"assistant","content":[{"type":"tool_call","id":"call-1",
                                      "name":"lookup","arguments":{"a":1}}]},
      {"role":"user","content":[{"type":"tool_result","tool_call_id":"call-1",
                                 "result":{"ok":true},"is_error":false}]}
    ]
  })";
  auto restored = harnesscpp::Conversation::from_json({.text = input});
  REQUIRE(restored);
  CHECK(restored->message_count() == 3);
  CHECK(restored->messages().back().role == harnesscpp::Role::user);

  const auto encoded = restored->to_json();
  REQUIRE(encoded);
  auto round_trip = harnesscpp::Conversation::from_json(*encoded);
  REQUIRE(round_trip);
  const auto reencoded = round_trip->to_json();
  REQUIRE(reencoded);
  CHECK(reencoded->text == encoded->text);
  CHECK(round_trip->messages().back().role == harnesscpp::Role::user);
}

TEST_CASE("restored tool-call argument keys holding control characters re-encode") {
  // Guards the fuzz find in issue #108: a document whose tool-call arguments hold
  // an object *key* with control characters must re-encode with that key escaped
  // rather than raw. A document the parser accepts must re-encode, and the
  // encoding must be a fixed point.
  const auto round_trips = [](const std::string& text) {
    auto restored = harnesscpp::Conversation::from_json(schemacpp::Json{.text = text});
    REQUIRE(restored);
    auto encoded = restored->to_json();
    REQUIRE(encoded);
    auto reread = harnesscpp::Conversation::from_json(*encoded);
    REQUIRE(reread);
    auto re_encoded = reread->to_json();
    REQUIRE(re_encoded);
    CHECK(re_encoded->text == encoded->text);
    return encoded->text;
  };

  const auto minimal = round_trips(
      R"({"messages":[{"content":[{"arguments":{"a\u0000b\u000ec":1},"id":"call-1",)"
      R"("name":"lookup","type":"tool_call"}],"role":"assistant"}],)"
      R"("system_prompt":"","version":1})");
  CHECK(minimal.find(R"("a\u0000b\u000Ec")") != std::string::npos);

  // The fuzzer's own input.
  static_cast<void>(round_trips(
      R"({"messages":[{"content":[{"text":"Qteousin","type":"text"}],"role":"user"},{"content":[{"arguments":{"a":0,"z":[{"conten":[{"text":"Question","type":"text"}],"role":"user"},{"c#ntent":[{"argumentAs":{"a":1,"z":2},"id":"call/1","name":"lookuxt"}],"role":"assistant"}],"system_prompt":"Guide\ncarefully.","BBBBBBBBmessagesBBBBBBB":[],"ssystem_+messages":[],"systept":"","l":[],"leBBBmessagesBBBBBBB":[],"\u0000s\u000e86Fssystem_+m%ssag*es":[],"legesBBBBBBB":[],"leBBBBBBBBBBBBBBes":[],"systeptBBBBBBBpt":"Guide\ncarefully.","version":1},"id":"messagecall-1","name":"lookup","type":"tool_call"}],"role":"assistant"},{"content":[{"is_error":false,"result":{"[[[[]]]]a":[true,3],"z":null},"tool_call_id":"call-2","type":"tool_result"}],"role":"user"},{"content":[{"text":"Answer","type":"text"}],"role":"assistant"}],"system_prompt":"Guide\ncarefully.","version":1})"));
}
