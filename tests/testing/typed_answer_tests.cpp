// Typed turns end to end: the real worker, provider encoders and decoders, turn
// machine, pump, and HTTP transport, against a scripted server. Like the rest of
// this suite it reaches harnesscpp through the installed public surface alone.
#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using harnesscpp::test_support::pump_until;
using harnesscpp::test_support::scripted_response;
using harnesscpp::test_support::start_server;
using harnesscpp::test_support::test_config;
using harnesscpp::test_support::unwrap;
using harnesscpp::testing::ScriptedServer;

namespace {

struct Verdict {
  [[= schemacpp::description{"Is the claim supported?"}]] bool supported{};
  std::string reason{};
};

struct Comparison {
  Verdict first;
  Verdict second;
};

struct Batch {
  schemacpp::JsonObject metadata;
  schemacpp::JsonArray records;
  schemacpp::Json extra;
};

struct LookupArguments {
  std::string topic{};
};

// How many times known_reason() has run, so a test can count its decodes.
std::size_t reason_checks = 0;

[[nodiscard]] schemacpp::Status known_reason(const std::string& reason) {
  ++reason_checks;
  if (reason == "It is rock.") {
    return {};
  }
  return schemacpp::fail("must cite the almanac", "no almanac entry matches");
}

// A Verdict whose reason a validator checks and whose confidence is bounded.
struct CheckedVerdict {
  bool supported{};
  [[= schemacpp::check<&known_reason>]] std::string reason{};
  [[= schemacpp::range{.min = 1, .max = 5}]] std::int32_t confidence{3};
};

// A CheckedVerdict that also carries a structured field, for DecodeOptions tests.
struct CoercedVerdict {
  bool supported{};
  [[= schemacpp::check<&known_reason>]] std::string reason{};
  [[= schemacpp::range{.min = 1, .max = 5}]] std::int32_t confidence{3};
  std::vector<std::string> sources{};
};

// How many times MemberCheckedVerdict::verify() has run.
std::size_t member_verdict_checks = 0;

struct MemberCheckedVerdict {
  bool supported{};
  std::string reason{};

  [[= schemacpp::validator]] schemacpp::Status verify() const {
    ++member_verdict_checks;
    if (reason == "It is rock.") {
      return {};
    }
    return schemacpp::fail("must cite the almanac", "no almanac entry matches");
  }
};

constexpr std::string_view valid_answer =
    R"({"supported":false,"reason":"It is rock."})";
constexpr std::string_view canonical_answer =
    R"({"reason":"It is rock.","supported":false})";

[[nodiscard]] harnesscpp::Config
server_config(const ScriptedServer& server,
              const harnesscpp::ProviderDialect dialect =
                  harnesscpp::ProviderDialect::anthropic) {
  auto config = test_config();
  config.base_url = server.url();
  config.dialect = dialect;
  return config;
}

[[nodiscard]] harnesscpp::testing::ToolUseBlock
respond(const std::string_view id, const std::string_view arguments) {
  return {.id = id, .name = "respond", .arguments = arguments};
}

[[nodiscard]] bool contains(const std::string& text, const std::string_view needle) {
  return text.find(needle) != std::string::npos;
}

// Both dialects encode the committed answer as an assistant text block; a JSON
// string escapes its quotes.
[[nodiscard]] std::string escaped(const std::string_view json) {
  auto quoted = schemacpp::escape_json_string(json);
  return quoted.substr(1, quoted.size() - 2);
}

// The committed history holds no block that names the response tool, so the
// next request is valid whether or not it offers one.
void require_answer_only_as_text(const harnesscpp::Conversation& conversation) {
  for (const auto& message : conversation.messages()) {
    for (const auto& block : message.content) {
      const auto* call = std::get_if<harnesscpp::ToolCallBlock>(&block);
      CHECK((call == nullptr || call->name != "respond"));
    }
  }
  const auto& reply = conversation.messages().back();
  CHECK(reply.role == harnesscpp::Role::assistant);
  const auto* answer = std::get_if<harnesscpp::TextBlock>(&reply.content.back());
  REQUIRE(answer != nullptr);
  CHECK(answer->text == canonical_answer);
}

} // namespace

TEST_CASE(
    "compact typed answers use local references on the wire and decode normally") {
  using schemacpp::SchemaMode::compact;
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream({respond(
      "toolu_1", R"({"first":{"supported":true},"second":{"supported":false}})")})));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  auto answer =
      unwrap(harness.ask<Comparison, compact>(conversation, "Compare claims"));
  CHECK(answer.value.first.supported);
  CHECK_FALSE(answer.value.second.supported);
  const auto format = harnesscpp::response_format<Comparison, compact>();
  CHECK(contains(format.schema.text, "$defs"));
  CHECK(contains(server.requests().front().body, format.schema.text));
  CHECK_FALSE(contains(harnesscpp::response_format<Comparison>().schema.text, "$defs"));
}

TEST_CASE("reflected tool calls and ask use canonical raw fields after a correction") {
  constexpr auto input =
      R"({"metadata":{ "z":1, "a":{} },"records":[ { "n":2.50 } ],"extra":null})";
  const auto source = schemacpp::decode<Batch>(input);
  REQUIRE(source);
  CHECK(source->metadata.text == R"({ "z":1, "a":{} })");
  CHECK(source->records.text == R"([ { "n":2.50 } ])");
  const auto canonical = schemacpp::decode<Batch>(input, {.canonicalize_json = true});
  REQUIRE(canonical);
  CHECK(canonical->metadata.text == R"({"a":{},"z":1})");
  CHECK(canonical->records.text == R"([{"n":2.5}])");

  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {{.id = "a", .name = "echo", .arguments = input}})));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("b", R"({"metadata":null,"records":[],"extra":0})")})));
  server.enqueue(scripted_response(
      harnesscpp::testing::anthropic_tool_stream({respond("c", input)})));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  std::optional<Batch> received;
  REQUIRE(harness.tools().add<Batch>({.name = "echo"}, [&](Batch batch) {
    received = batch;
    return batch;
  }));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  auto answer = unwrap(harness.ask<Batch>(conversation, "Echo this batch"));
  REQUIRE(received);
  for (const auto* batch : {&*received, &answer.value}) {
    CHECK(batch->metadata.text == canonical->metadata.text);
    CHECK(batch->records.text == canonical->records.text);
    CHECK(batch->extra.text == "null");
  }
  CHECK(answer.completion.answer_attempt_count == 2);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 3);
  const auto body = schemacpp::JsonView::parse(requests[0].body);
  REQUIRE(body);
  for (const auto path : {"/tools/0/input_schema", "/tools/1/input_schema"}) {
    const auto schema = body->at_pointer(path);
    REQUIRE(schema);
    CHECK(schema->source() == harnesscpp::response_format<Batch>().schema.text);
  }
  CHECK(requests[1].body.contains(
      escaped(R"({"extra":null,"metadata":{"a":{},"z":1},"records":[{"n":2.5}]})")));
  CHECK(requests[2].body.contains("$.metadata must be an object"));

  answer.value.metadata.text = "[]";
  const auto invalid_object = schemacpp::encode(answer.value, {.validate = true});
  REQUIRE_FALSE(invalid_object);
  REQUIRE(invalid_object.error().issues.size() == 1);
  CHECK(invalid_object.error().issues[0].kind == schemacpp::IssueKind::wrong_type);
  CHECK(schemacpp::json_pointer(invalid_object.error().issues[0].path) == "/metadata");

  answer.value.metadata.text = canonical->metadata.text;
  answer.value.records.text = "{}";
  const auto invalid_array = schemacpp::encode(answer.value, {.validate = true});
  REQUIRE_FALSE(invalid_array);
  REQUIRE(invalid_array.error().issues.size() == 1);
  CHECK(invalid_array.error().issues[0].kind == schemacpp::IssueKind::wrong_type);
  CHECK(schemacpp::json_pointer(invalid_array.error().issues[0].path) == "/records");
}

TEST_CASE("send delivers empty raw containers and an unrestricted scalar") {
  using schemacpp::SchemaMode::compact;
  constexpr auto empty = R"({"extra":42,"metadata":{},"records":[]})";
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream(
      {{.id = "tool", .name = "echo", .arguments = empty}})));
  server.enqueue(scripted_response(
      harnesscpp::testing::openai_tool_stream({respond("call", empty)})));
  auto harness = unwrap(harnesscpp::Harness::create(
      server_config(server, harnesscpp::ProviderDialect::openai_compatible)));
  REQUIRE(
      harness.tools().add<Batch, compact>({.name = "echo"}, [](Batch b) { return b; }));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  std::optional<harnesscpp::Result<harnesscpp::Answered<Batch>>> finished;
  auto turn = unwrap(harness.send<Batch, compact>(
      conversation, "Get a batch",
      {.on_finished = [&](auto result) { finished = std::move(result); }}));
  REQUIRE(pump_until(harness, [&] { return turn.finished(); }));
  REQUIRE(finished);
  REQUIRE(*finished);
  CHECK((*finished)->value.metadata.text == "{}");
  CHECK((*finished)->value.records.text == "[]");
  CHECK((*finished)->value.extra.text == "42");
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto body = schemacpp::JsonView::parse(requests[0].body);
  REQUIRE(body);
  for (const auto path :
       {"/tools/0/function/parameters", "/tools/1/function/parameters"}) {
    const auto schema = body->at_pointer(path);
    REQUIRE(schema);
    CHECK(schema->source() ==
          harnesscpp::response_format<Batch, compact>().schema.text);
  }
  CHECK(requests[1].body.contains(R"("content":)" +
                                  schemacpp::escape_json_string(empty)));
}

TEST_CASE("a duplicate inside an opaque answer is rejected before normalization") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream({respond(
      "call",
      R"({"metadata":{},"records":[{"private":1,"\u0070rivate":2}],"extra":null})")})));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  const auto result = harness.ask<Batch>(conversation, "Get a batch");
  REQUIRE_FALSE(result);
  CHECK(result.error().category == harnesscpp::ErrorCategory::protocol);
  CHECK(result.error().message.contains("duplicate object key"));
  CHECK_FALSE(result.error().message.contains("rivate"));
  CHECK(conversation.message_count() == 0);
}

TEST_CASE("typed answers retain issue details and distinguish truncated reports") {
  auto format = harnesscpp::response_format<Verdict>();
  std::string object = "{";
  for (std::size_t i = 0; i <= schemacpp::max_issues; ++i) {
    if (i != 0) {
      object += ",";
    }
    object += "\"key" + std::to_string(i) + "\":true";
  }
  object += "}";
  const auto rejected = format.validate({.text = object});
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().issues_truncated);
  REQUIRE(rejected.error().issues.size() == schemacpp::max_issues);
  CHECK(rejected.error().issues.front().unknown_key == "key0");
  const auto malformed = format.validate({.text = "{"});
  REQUIRE_FALSE(malformed);
  REQUIRE(malformed.error().json_location);
  CHECK(malformed.error().json_location->offset == 1);
}

TEST_CASE("ask decodes an Anthropic answer and the next turn re-encodes it") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_text_tool_stream(
      "Checked the almanac.", {respond("toolu_1", valid_answer)})));
  server.enqueue(
      scripted_response(harnesscpp::testing::anthropic_text_stream("Anything else?")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  auto answered =
      unwrap(harness.ask<Verdict>(conversation, "Is the moon made of cheese?"));

  CHECK_FALSE(answered.value.supported);
  CHECK(answered.value.reason == "It is rock.");
  const auto& completion = answered.completion;
  CHECK(completion.finish_reason == harnesscpp::FinishReason::completed);
  CHECK(completion.text == "Checked the almanac.");
  REQUIRE(completion.structured);
  CHECK(completion.structured->text == canonical_answer);
  CHECK(completion.answer_attempt_count == 1);

  const auto first = server.requests().front().body;
  CHECK(contains(first, R"("tool_choice":{"type":"any"})"));
  CHECK(contains(first, R"("name":"respond")"));
  CHECK(contains(first, "Is the claim supported?"));

  REQUIRE(conversation.message_count() == 2);
  require_answer_only_as_text(conversation);

  // A plain follow-up offers no response tool, forces nothing, and carries the
  // answer as the assistant's text.
  const auto follow_up = unwrap(harness.send_and_wait(conversation, "Thanks."));
  CHECK(follow_up.text == "Anything else?");
  CHECK_FALSE(follow_up.structured);
  const auto second = server.requests().back().body;
  CHECK_FALSE(contains(second, "tool_choice"));
  CHECK_FALSE(contains(second, "respond"));
  CHECK_FALSE(contains(second, "tool_use"));
  CHECK(contains(second, escaped(canonical_answer)));
  CHECK(conversation.message_count() == 4);
}

TEST_CASE("send<T> completes an OpenAI-compatible answer that persists and replays") {
  auto server = start_server();
  // A server forcing a tool call may finish with `stop` rather than `tool_calls`.
  server.enqueue(scripted_response(harnesscpp::testing::openai_text_tool_stream(
      "Checked.", {respond("call_1", valid_answer)}, "chatcmpl-answer", "stop")));
  server.enqueue(
      scripted_response(harnesscpp::testing::openai_text_stream("Anything else?")));
  auto harness = unwrap(harnesscpp::Harness::create(
      server_config(server, harnesscpp::ProviderDialect::openai_compatible)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  std::string streamed;
  std::optional<harnesscpp::Result<harnesscpp::Answered<Verdict>>> finished;
  auto turn = unwrap(harness.send<Verdict>(
      conversation, "Is the moon made of cheese?",
      {
          .on_text_delta = [&streamed](std::string_view text) { streamed += text; },
          .on_finished =
              [&finished](harnesscpp::Result<harnesscpp::Answered<Verdict>> result) {
                finished = std::move(result);
              },
      }));
  REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));

  REQUIRE(finished);
  REQUIRE(*finished);
  CHECK(streamed == "Checked.");
  // The callback receives the decoded value, beside the completion that carries
  // the same answer as canonical JSON.
  CHECK((*finished)->value.reason == "It is rock.");
  CHECK_FALSE((*finished)->value.supported);
  CHECK((*finished)->completion.text == "Checked.");
  REQUIRE((*finished)->completion.structured);
  CHECK((*finished)->completion.structured->text == canonical_answer);
  CHECK(contains(server.requests().front().body, R"("tool_choice":"required")"));
  require_answer_only_as_text(conversation);

  // The answered history round-trips through persistence and replays as text.
  const auto saved = unwrap(conversation.to_json());
  auto restored = unwrap(harnesscpp::Conversation::from_json(saved));
  CHECK(unwrap(restored.to_json()).text == saved.text);
  require_answer_only_as_text(restored);
  static_cast<void>(unwrap(harness.send_and_wait(restored, "Thanks.")));
  const auto second = server.requests().back().body;
  CHECK_FALSE(contains(second, "tool_choice"));
  CHECK_FALSE(contains(second, "tool_calls"));
  CHECK(contains(second, escaped(canonical_answer)));
}

TEST_CASE("an invalid answer goes back to the model, which corrects it") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", R"({"supported":"no","reason":"It is rock."})")},
      "msg_first")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_2", valid_answer)}, "msg_second")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  const auto answered =
      unwrap(harness.ask<Verdict>(conversation, "Is the moon made of cheese?"));

  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.completion.answer_attempt_count == 2);
  CHECK(answered.completion.tool_round_count == 1);
  CHECK(answered.completion.tool_call_count == 0);
  CHECK(answered.completion.attempt_count == 2);
  // The retry request carried the rejection, whose text names the path at fault.
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(contains(requests[1].body, R"("is_error":true,"tool_use_id":"toolu_1")"));
  CHECK(contains(requests[1].body, "$.supported"));
  // History keeps the question and the accepted answer, not the attempt.
  REQUIRE(conversation.message_count() == 2);
  require_answer_only_as_text(conversation);
}

TEST_CASE("an answer's constraints and validators reach the model, and ask runs "
          "them once per candidate") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", R"({"supported":false,"reason":"cheese","confidence":9})")},
      "msg_first")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_2", valid_answer)}, "msg_second")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  reason_checks = 0;

  const auto answered =
      unwrap(harness.ask<CheckedVerdict>(conversation, "Is the moon made of cheese?"));

  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.value.confidence == 3);
  CHECK(answered.completion.answer_attempt_count == 2);
  // One check for each candidate: ask() returns the answer the validator kept.
  CHECK(reason_checks == 2);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(contains(requests[0].body, R"("maximum":5,"minimum":1)"));
  // Both issues go back at once; the validator's host text does not.
  CHECK(contains(requests[1].body, "$.confidence must be at most 5"));
  CHECK(contains(requests[1].body, "$.reason must cite the almanac"));
  CHECK_FALSE(contains(requests[1].body, "almanac entry"));
}

TEST_CASE("send<T> delivers the answer its validator kept, so validators run once "
          "per candidate") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", R"({"supported":false,"reason":"cheese","confidence":9})")},
      "msg_first")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_2", valid_answer)}, "msg_second")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  reason_checks = 0;

  std::optional<harnesscpp::Result<harnesscpp::Answered<CheckedVerdict>>> finished;
  std::size_t checks_at_delivery = 0;
  auto turn = unwrap(harness.send<CheckedVerdict>(
      conversation, "Is the moon made of cheese?",
      {.on_finished =
           [&](harnesscpp::Result<harnesscpp::Answered<CheckedVerdict>> result) {
             checks_at_delivery = reason_checks;
             finished = std::move(result);
           }}));
  REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));

  REQUIRE(finished);
  REQUIRE(*finished);
  CHECK((*finished)->value.reason == "It is rock.");
  CHECK((*finished)->value.confidence == 3);
  CHECK((*finished)->completion.answer_attempt_count == 2);
  // One check for each candidate, and none to deliver the value: the history is
  // committed by then, and a validator that reads host state must not get a
  // second chance to refuse it.
  CHECK(checks_at_delivery == 2);
  CHECK(reason_checks == 2);
  CHECK(conversation.message_count() == 2);
}

TEST_CASE("send<T> delivers a failed typed turn as its error") {
  auto server = start_server();
  // A reply that calls no tool fails a typed turn.
  server.enqueue(
      scripted_response(harnesscpp::testing::anthropic_text_stream("It is rock.")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  std::optional<harnesscpp::Result<harnesscpp::Answered<Verdict>>> finished;
  auto turn = unwrap(harness.send<Verdict>(
      conversation, "Is the moon made of cheese?",
      {.on_finished =
           [&finished](harnesscpp::Result<harnesscpp::Answered<Verdict>> result) {
             finished = std::move(result);
           }}));
  REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));

  REQUIRE(finished);
  REQUIRE_FALSE(*finished);
  CHECK(finished->error().category == harnesscpp::ErrorCategory::protocol);
  CHECK(conversation.empty());
}

TEST_CASE("ask reports malformed Base64 and accepts the corrected bytes") {
  using std::byte;
  struct Reply {
    std::vector<byte> data;
    std::vector<byte> empty;
    std::vector<byte> binary;
  };
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("bad", R"({"data":"SGl=","empty":"","binary":"AP+A"})")})));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("ok", R"({"data":"SGk=","empty":"","binary":"AP+A"})")})));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  const auto answer = unwrap(harness.ask<Reply>(conversation, "Get the attachments"));
  CHECK(answer.completion.answer_attempt_count == 2);
  CHECK(answer.value.empty.empty());
  CHECK(answer.value.data == std::vector{byte{'H'}, byte{'i'}});
  CHECK(answer.value.binary == std::vector{byte{0}, byte{0xff}, byte{0x80}});

  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto retry = schemacpp::JsonView::parse(requests.back().body);
  REQUIRE(retry);
  const auto feedback = retry->at_pointer("/messages/2/content/0/content");
  REQUIRE(feedback);
  CHECK(feedback->string() == R"({"error":"$.data must be valid base64"})");
}

TEST_CASE("a typed answer's validator error lists its issues") {
  auto format = harnesscpp::response_format<CheckedVerdict>();
  const auto rejected =
      format.validate(schemacpp::Json{.text = R"({"reason":"cheese","confidence":0})"});
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == harnesscpp::ErrorCategory::invalid_argument);
  REQUIRE(rejected.error().issues.size() == 2);
  CHECK(rejected.error().model_message ==
        "$.reason must cite the almanac\n$.confidence must be at least 1");
  CHECK(rejected.error().message ==
        "$.reason no almanac entry matches\n$.confidence must be at least 1");
}

TEST_CASE("ask retries a member validator rejection and runs it once for the accepted "
          "answer") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", R"({"supported":false,"reason":"cheese"})")}, "msg_first")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_2", valid_answer)}, "msg_second")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  member_verdict_checks = 0;

  const auto answered = unwrap(
      harness.ask<MemberCheckedVerdict>(conversation, "Is the moon made of cheese?"));

  CHECK_FALSE(answered.value.supported);
  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.completion.answer_attempt_count == 2);
  // One run for the rejected attempt and one for the accepted one: ask() returns
  // the accepted answer without running the member validator again on commit.
  CHECK(member_verdict_checks == 2);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(contains(requests[1].body, "$ must cite the almanac"));
  CHECK_FALSE(contains(requests[1].body, "almanac entry"));
  REQUIRE(conversation.message_count() == 2);
  require_answer_only_as_text(conversation);
}

// The prose beside a rejected answer stays in history as an assistant message of
// its own, directly before the assistant message that carries the accepted
// answer. The Messages API takes one message per role turn, so the next request
// must merge the two.
TEST_CASE("an Anthropic follow-up after a rejected answer alternates roles") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_text_tool_stream(
      "Let me answer.",
      {respond("toolu_1", R"({"supported":"no","reason":"It is rock."})")},
      "msg_first")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_text_tool_stream(
      "Checked the almanac.", {respond("toolu_2", valid_answer)}, "msg_second")));
  server.enqueue(
      scripted_response(harnesscpp::testing::anthropic_text_stream("Anything else?")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  const auto answered =
      unwrap(harness.ask<Verdict>(conversation, "Is the moon made of cheese?"));
  CHECK(answered.completion.answer_attempt_count == 2);
  CHECK(answered.completion.text == "Checked the almanac.");
  REQUIRE(conversation.message_count() == 3);
  require_answer_only_as_text(conversation);

  static_cast<void>(unwrap(harness.send_and_wait(conversation, "Thanks.")));
  const auto follow_up = server.requests().back().body;
  const auto body = schemacpp::JsonView::parse(schemacpp::Json{.text = follow_up});
  REQUIRE(body);
  const auto messages = body->find("messages");
  REQUIRE(messages);
  std::vector<std::string> roles;
  for (std::size_t index = 0; index < messages->size(); ++index) {
    const auto role = messages->at(index).value().find("role").value().string();
    REQUIRE(role);
    roles.emplace_back(*role);
  }
  CHECK(roles == std::vector<std::string>{"user", "assistant", "user"});
  CHECK_FALSE(contains(follow_up, "respond"));
  CHECK_FALSE(contains(follow_up, "tool_use"));
  CHECK(contains(follow_up, "Let me answer."));
  CHECK(contains(follow_up, escaped(canonical_answer)));
}

// Past max_tool_calls_per_turn a plain turn is told to answer without tools, but
// a typed turn still requires a tool call and can only end on its response tool,
// so the refusal names that tool. A dynamic format with its own name and host
// validator shows the name is the turn's; ask<T> reaches the same path.
TEST_CASE("the per-turn call limit tells a typed turn to finish on its response tool") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream({
      {.id = "call_first", .name = "lookup", .arguments = R"({"topic":"moon"})"},
      {.id = "call_second", .name = "lookup", .arguments = R"({"topic":"rock"})"},
  })));
  server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream(
      {{.id = "call_answer", .name = "verdict", .arguments = valid_answer}},
      "chatcmpl-answer")));
  harnesscpp::ToolRegistry tools;
  REQUIRE(tools.add<LookupArguments>(
      {.name = "lookup", .description = "Look a topic up"},
      [](LookupArguments arguments) { return "notes on " + arguments.topic; }));
  auto config = server_config(server, harnesscpp::ProviderDialect::openai_compatible);
  config.max_tool_calls_per_turn = 1;
  auto harness = unwrap(harnesscpp::Harness::create(config, std::move(tools)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  std::vector<std::string> validated;
  const auto completion = unwrap(harness.send_and_wait_structured(
      conversation, "Is the moon made of cheese?",
      harnesscpp::ResponseFormat{
          .name = "verdict",
          .schema = {.text = std::string{schemacpp::input_schema_v<Verdict>}},
          .validate =
              [&validated](const schemacpp::Json& answer) -> harnesscpp::Status {
            validated.push_back(answer.text);
            return {};
          },
      }));

  CHECK(completion.rejected_tool_call_count == 1);
  REQUIRE(completion.structured);
  // The host's validator saw the canonical answer once.
  CHECK(validated == std::vector<std::string>{std::string{canonical_answer}});
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(contains(requests[0].body, R"("name":"verdict")"));
  // An empty description selects harnesscpp's instruction for the response tool.
  CHECK(contains(requests[0].body, "exactly once, on its own"));
  const auto& follow_up = requests[1].body;
  CHECK(contains(follow_up, R"("tool_choice":"required")"));
  CHECK_FALSE(contains(follow_up, R"("tool_choice":"none")"));
  CHECK(contains(follow_up, "tool call limit for this turn reached; call verdict on "
                            "its own with your final answer"));
  CHECK_FALSE(contains(follow_up, "respond without calling tools"));
}

TEST_CASE("Anthropic typed turns past max_tool_calls_per_turn keep tool_choice any") {
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {
          {.id = "toolu_first", .name = "lookup", .arguments = R"({"topic":"moon"})"},
          {.id = "toolu_second", .name = "lookup", .arguments = R"({"topic":"rock"})"},
      },
      "msg_tools")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_answer", valid_answer)}, "msg_answer")));
  harnesscpp::ToolRegistry tools;
  REQUIRE(tools.add<LookupArguments>(
      {.name = "lookup", .description = "Look a topic up"},
      [](LookupArguments arguments) { return "notes on " + arguments.topic; }));
  auto config = server_config(server);
  config.max_tool_calls_per_turn = 1;
  auto harness = unwrap(harnesscpp::Harness::create(config, std::move(tools)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  const auto answered =
      unwrap(harness.ask<Verdict>(conversation, "Is the moon made of cheese?"));

  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.completion.rejected_tool_call_count == 1);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto& follow_up = requests[1].body;
  CHECK(contains(follow_up, R"("tool_choice":{"type":"any"})"));
  CHECK_FALSE(contains(follow_up, R"("tool_choice":{"type":"none"})"));
  CHECK(contains(follow_up, "tool call limit for this turn reached; call respond on "
                            "its own with your final answer"));
}

TEST_CASE("send_structured rejects a response format that cannot be offered") {
  auto server = start_server();
  harnesscpp::ToolRegistry tools;
  REQUIRE(tools.add<LookupArguments>({.name = "lookup", .description = "Look it up"},
                                     [](LookupArguments) { return 1; }));
  auto harness =
      unwrap(harnesscpp::Harness::create(server_config(server), std::move(tools)));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  const auto rejected = [&](harnesscpp::ResponseFormat format) {
    const auto turn =
        harness.send_structured(conversation, "question", std::move(format));
    REQUIRE_FALSE(turn);
    CHECK(turn.error().category == harnesscpp::ErrorCategory::invalid_argument);
    return turn.error().message;
  };
  CHECK(rejected({.name = "lookup", .schema = {.text = "{}"}}) ==
        "response format name \"lookup\" is a registered tool");
  CHECK(rejected({.name = "", .schema = {.text = "{}"}}) ==
        "response format name must not be empty");
  CHECK(rejected({.schema = {.text = "[]"}}) ==
        "response format schema must be a valid JSON object");
  CHECK(rejected({.schema = {.text = "{"}}).contains("line 1, column 2"));
  // Nothing was accepted, so the Conversation is free and nothing was sent.
  CHECK(server.requests().empty());
  server.enqueue(scripted_response(
      harnesscpp::testing::anthropic_tool_stream({respond("toolu_1", valid_answer)})));
  CHECK(harness.ask<Verdict>(conversation, "Is the moon made of cheese?"));
}

TEST_CASE("hand-written tool and response schemas reach the model in their own order") {
  const schemacpp::Json schema{.text = R"({ "type":"object", "properties": {
    "parts":{"type":"array","items":{"type":"string","contentEncoding":"base64"}}
  } })"};
  constexpr std::string_view expected =
      R"({"type":"object","properties":{"parts":{"type":"array","items":{"type":"string","contentEncoding":"base64"}}}})";

  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", R"({ "parts" : ["SGk="] })")})));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  REQUIRE(harness.tools().add_dynamic(
      {.name = "upload", .description = "Upload parts", .input_schema = schema},
      [](schemacpp::Json value) -> harnesscpp::Result<schemacpp::Json> {
        return value;
      }));
  const auto manifest = unwrap(harness.tools().to_json());
  CHECK(manifest.text.contains(expected));

  auto conversation = unwrap(harnesscpp::Conversation::create());
  std::string validated;
  REQUIRE(harness.send_and_wait_structured(
      conversation, "List the parts",
      {.schema = {.text = R"({ "type":"object", "required":["parts"] })"},
       .validate = [&](const schemacpp::Json& answer) -> harnesscpp::Status {
         validated = answer.text;
         return {};
       }}));
  CHECK(validated == R"({"parts":["SGk="]})");
  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  const auto body = schemacpp::JsonView::parse(requests.front().body);
  REQUIRE(body);
  const auto upload = body->at_pointer("/tools/0/input_schema");
  const auto respond_schema = body->at_pointer("/tools/1/input_schema");
  REQUIRE(upload);
  REQUIRE(respond_schema);
  CHECK(upload->source() == expected);
  CHECK(respond_schema->source() == R"({"type":"object","required":["parts"]})");
}

TEST_CASE("a strict typed answer is sent for enforcement and still validated") {
  using schemacpp::SchemaMode::strict;
  // The provider does not enforce the bound on confidence, so a call that fits the
  // schema can still be wrong.
  constexpr std::string_view out_of_range =
      R"({"supported":false,"reason":"It is rock.","confidence":9})";
  constexpr std::string_view in_range =
      R"({"supported":false,"reason":"It is rock.","confidence":4})";
  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", out_of_range)}, "msg_1")));
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_2", in_range)}, "msg_2")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  REQUIRE(harness.tools().add<LookupArguments>({.name = "lookup"},
                                               [](LookupArguments) { return 1; }));
  auto conversation = unwrap(harnesscpp::Conversation::create());

  const auto answered = unwrap(
      harness.ask<CheckedVerdict, strict>(conversation, "Is the moon made of cheese?"));

  CHECK(answered.value.confidence == 4);
  CHECK(answered.completion.answer_attempt_count == 2);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(contains(requests[1].body, "$.confidence must be at most 5"));
  const auto body = schemacpp::JsonView::parse(requests.front().body);
  REQUIRE(body);
  CHECK_FALSE(body->at_pointer("/tools/0/strict"));
  REQUIRE(body->at_pointer("/tools/1/strict"));
  CHECK(body->at_pointer("/tools/1/strict")->boolean() == true);
  CHECK(body->at_pointer("/tools/1/input_schema")->source() ==
        schemacpp::input_schema_v<CheckedVerdict, strict>);
}

TEST_CASE("ask<T> honors DecodeOptions without changing the response schema") {
  constexpr std::string_view coerced_json =
      R"({"supported":"false","reason":"It is rock.","confidence":"4","sources":"[\"almanac\"]"})";

  auto server = start_server();
  server.enqueue(scripted_response(harnesscpp::testing::anthropic_tool_stream(
      {respond("toolu_1", coerced_json)}, "msg_first")));
  auto harness = unwrap(harnesscpp::Harness::create(server_config(server)));
  auto conversation = unwrap(harnesscpp::Conversation::create());
  reason_checks = 0;

  const auto answered = unwrap(
      harness.ask<CoercedVerdict>(conversation, "Is the moon made of cheese?",
                                  {.coerce_scalars = true, .coerce_structures = true}));

  CHECK_FALSE(answered.value.supported);
  CHECK(answered.value.reason == "It is rock.");
  CHECK(answered.value.confidence == 4);
  CHECK(answered.value.sources == std::vector<std::string>{"almanac"});
  CHECK(answered.completion.answer_attempt_count == 1);
  CHECK(reason_checks == 1);
  // structured holds the answer as the model sent it, not a re-encoding of value.
  REQUIRE(answered.completion.structured);
  CHECK(
      answered.completion.structured->text ==
      R"({"confidence":"4","reason":"It is rock.","sources":"[\"almanac\"]","supported":"false"})");
  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  CHECK(contains(requests[0].body, schemacpp::input_schema_v<CoercedVerdict>));
}

TEST_CASE("send<T> honors DecodeOptions for coerced answers") {
  constexpr std::string_view coerced_json =
      R"({"supported":"false","reason":"It is rock.","confidence":"4","sources":"[\"almanac\"]"})";
  constexpr std::string_view strict_json =
      R"({"supported":false,"reason":"It is rock.","confidence":4,"sources":["almanac"]})";

  // Default options stay strict and reject stringified answers until corrected.
  {
    auto server = start_server();
    server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream(
        {respond("call_1", coerced_json)}, "chatcmpl-1")));
    server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream(
        {respond("call_2", strict_json)}, "chatcmpl-2")));
    auto harness = unwrap(harnesscpp::Harness::create(
        server_config(server, harnesscpp::ProviderDialect::openai_compatible)));
    auto conversation = unwrap(harnesscpp::Conversation::create());

    std::optional<harnesscpp::Result<harnesscpp::Answered<CoercedVerdict>>> finished;
    auto turn = unwrap(harness.send<CoercedVerdict>(
        conversation, "Is the moon made of cheese?",
        {.on_finished =
             [&finished](
                 harnesscpp::Result<harnesscpp::Answered<CoercedVerdict>> result) {
               finished = std::move(result);
             }}));
    REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));
    REQUIRE(finished);
    REQUIRE(*finished);
    CHECK((*finished)->completion.answer_attempt_count == 2);
  }

  // Forwarded DecodeOptions accept stringified answers on the first attempt.
  {
    auto server = start_server();
    server.enqueue(scripted_response(harnesscpp::testing::openai_tool_stream(
        {respond("call_1", coerced_json)}, "chatcmpl-1")));
    auto harness = unwrap(harnesscpp::Harness::create(
        server_config(server, harnesscpp::ProviderDialect::openai_compatible)));
    auto conversation = unwrap(harnesscpp::Conversation::create());
    reason_checks = 0;

    std::optional<harnesscpp::Result<harnesscpp::Answered<CoercedVerdict>>> finished;
    auto turn = unwrap(harness.send<CoercedVerdict>(
        conversation, "Is the moon made of cheese?",
        {.on_finished =
             [&finished](
                 harnesscpp::Result<harnesscpp::Answered<CoercedVerdict>> result) {
               finished = std::move(result);
             }},
        {.coerce_scalars = true, .coerce_structures = true}));
    REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));

    REQUIRE(finished);
    REQUIRE(*finished);
    CHECK_FALSE((*finished)->value.supported);
    CHECK((*finished)->value.reason == "It is rock.");
    CHECK((*finished)->value.confidence == 4);
    CHECK((*finished)->value.sources == std::vector<std::string>{"almanac"});
    CHECK((*finished)->completion.answer_attempt_count == 1);
    CHECK(reason_checks == 1);
  }
}
