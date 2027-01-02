#include "support/scripted_server.hpp"
#include "support/streams.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <format>
#include <harness/harness.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using harness::Agent;
using harness::AgentConfig;
using harness::ErrorCategory;
using harness::FinishReason;
using harness::ProviderDialect;
using test_support::anthropic_block;
using test_support::anthropic_event;
using test_support::anthropic_text_stream;
using test_support::anthropic_tool_stream;
using test_support::openai_text_stream;
using test_support::openai_tool_stream;
using test_support::ScriptedResponse;
using test_support::ScriptedServer;
using test_support::ToolUseBlock;

struct CallTrace {
  std::vector<std::string> events{};
  std::vector<std::thread::id> threads{};
};

CallTrace* g_trace = nullptr;

struct ScopedTrace {
  CallTrace trace{};
  ScopedTrace() noexcept { g_trace = &trace; }
  ~ScopedTrace() { g_trace = nullptr; }
  ScopedTrace(const ScopedTrace&) = delete;
  ScopedTrace& operator=(const ScopedTrace&) = delete;
};

[[= schemacpp::tool{"Check order status"}]] std::string lookup_status(int order_id) {
  if (g_trace != nullptr) {
    g_trace->events.push_back(std::format("status:{}", order_id));
    g_trace->threads.push_back(std::this_thread::get_id());
  }
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

[[= schemacpp::tool{"Estimate delivery window"}]] std::string
    shipping_eta(int order_id) {
  if (g_trace != nullptr) {
    g_trace->events.push_back(std::format("eta:{}", order_id));
    g_trace->threads.push_back(std::this_thread::get_id());
  }
  return order_id == 1042 ? "Today by 6 PM" : "Unavailable";
}

[[= schemacpp::tool{"Echo a city"}]] std::string echo_city(std::string city) {
  return city;
}

[[nodiscard]] AgentConfig dialect_config(const ProviderDialect dialect,
                                         const ScriptedServer& server,
                                         std::string system_prompt = {}) {
  return AgentConfig{
      .base_url = dialect == ProviderDialect::openai_compatible ? server.url() + "/v1"
                                                                : server.url(),
      .api_key = dialect == ProviderDialect::anthropic ? "sk-ant-secret-key" : "",
      .model = dialect == ProviderDialect::anthropic ? "claude-test" : "qwen2.5:7b",
      .dialect = dialect,
      .system_prompt = std::move(system_prompt),
  };
}

[[nodiscard]] std::string text_stream_for(const ProviderDialect dialect,
                                          const std::string_view text) {
  return dialect == ProviderDialect::anthropic ? anthropic_text_stream(text)
                                               : openai_text_stream(text);
}

[[nodiscard]] std::string tool_stream_for(ProviderDialect dialect,
                                          std::initializer_list<ToolUseBlock> calls,
                                          std::string_view text = {}) {
  return dialect == ProviderDialect::anthropic
             ? anthropic_tool_stream(calls, "tool_use", text)
             : openai_tool_stream(calls, "tool_calls", text);
}

// Fragmented two-call streams: each call's JSON input arrives across multiple SSE
// deltas, and callers split the wire body into single-byte HTTP chunks.
constexpr std::string_view openai_fragmented_two_calls =
    R"(data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":"call_1","type":"function","function":{"name":"lookup_status","arguments":"{\"order_"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"id\":1042}"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":1,"id":"call_2","type":"function","function":{"name":"shipping_eta","arguments":"{\"order_id\":"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":1,"function":{"arguments":"1042}"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]}

data: {"id":"chatcmpl-multi","object":"chat.completion.chunk","choices":[],"usage":{"prompt_tokens":10,"completion_tokens":8,"total_tokens":18}}

data: [DONE]

)";

constexpr std::string_view anthropic_fragmented_two_calls =
    "event: message_start\n"
    R"(data: {"type":"message_start","message":{"id":"msg_multi","type":"message","role":"assistant","content":[],"model":"claude-test","stop_reason":null,"usage":{"input_tokens":10,"output_tokens":0}}})"
    "\n\n"
    "event: content_block_start\n"
    R"(data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_1","name":"lookup_status","input":{}}})"
    "\n\n"
    "event: content_block_delta\n"
    R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"order_"}})"
    "\n\n"
    "event: content_block_delta\n"
    R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"id\":1042}"}})"
    "\n\n"
    "event: content_block_stop\n"
    R"(data: {"type":"content_block_stop","index":0})"
    "\n\n"
    "event: content_block_start\n"
    R"(data: {"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_2","name":"shipping_eta","input":{}}})"
    "\n\n"
    "event: content_block_delta\n"
    R"(data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"order_id\":"}})"
    "\n\n"
    "event: content_block_delta\n"
    R"(data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"1042}"}})"
    "\n\n"
    "event: content_block_stop\n"
    R"(data: {"type":"content_block_stop","index":1})"
    "\n\n"
    "event: message_delta\n"
    R"(data: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":8}})"
    "\n\n"
    "event: message_stop\n"
    R"(data: {"type":"message_stop"})"
    "\n\n";

[[nodiscard]] ScriptedResponse paused_two_delta_stream(const ProviderDialect dialect) {
  if (dialect == ProviderDialect::anthropic) {
    const std::string part1 =
        "event: message_start\n"
        R"(data: {"type":"message_start","message":{"id":"msg_stream","type":"message","role":"assistant","content":[],"model":"claude-test","stop_reason":null,"usage":{"input_tokens":4,"output_tokens":0}}})"
        "\n\n"
        "event: content_block_start\n"
        R"(data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
        "\n\n"
        "event: content_block_delta\n"
        R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hello, "}})"
        "\n\n";
    const std::string part2 =
        "event: content_block_delta\n"
        R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"world!"}})"
        "\n\n"
        "event: content_block_stop\n"
        R"(data: {"type":"content_block_stop","index":0})"
        "\n\n"
        "event: message_delta\n"
        R"(data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":3}})"
        "\n\n"
        "event: message_stop\n"
        R"(data: {"type":"message_stop"})"
        "\n\n";
    return ScriptedResponse{
        .body = part1,
        .after_release = part2,
    };
  }
  const std::string part1 =
      R"(data: {"id":"chatcmpl-stream","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","content":"Hello, "},"finish_reason":null}]})"
      "\n\n";
  const std::string part2 =
      R"(data: {"id":"chatcmpl-stream","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"content":"world!"},"finish_reason":null}]})"
      "\n\n"
      R"(data: {"id":"chatcmpl-stream","object":"chat.completion.chunk","choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})"
      "\n\n"
      R"(data: {"id":"chatcmpl-stream","object":"chat.completion.chunk","choices":[],"usage":{"prompt_tokens":4,"completion_tokens":3,"total_tokens":7}})"
      "\n\n"
      "data: [DONE]\n\n";
  return ScriptedResponse{
      .body = part1,
      .after_release = part2,
  };
}

} // namespace

TEST_CASE("both dialects run fragmented multi-call tool rounds in order on caller "
          "thread") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);

  ScopedTrace scope;
  ScriptedServer server;
  server.enqueue({.request_id = "req-round-1",
                  .body = std::string{dialect == ProviderDialect::anthropic
                                          ? anthropic_fragmented_two_calls
                                          : openai_fragmented_two_calls},
                  .byte_chunked = true});
  server.enqueue({.request_id = "req-final",
                  .body = text_stream_for(dialect, "Order 1042 arrives today by 6 PM."),
                  .byte_chunked = true});

  auto agent = Agent::create(dialect_config(dialect, server));
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^lookup_status>().has_value());
  REQUIRE(agent->tools().add<^^shipping_eta>().has_value());

  const auto caller_thread = std::this_thread::get_id();
  const auto reply = agent->run("Status and ETA for order 1042?");
  REQUIRE(reply.has_value());

  CHECK(reply->text == "Order 1042 arrives today by 6 PM.");
  CHECK(reply->finish_reason == FinishReason::completed);
  CHECK(reply->tool_round_count == 1);
  CHECK(reply->tool_call_count == 2);
  CHECK(scope.trace.events == std::vector<std::string>{"status:1042", "eta:1042"});
  CHECK(scope.trace.threads ==
        std::vector<std::thread::id>{caller_thread, caller_thread});

  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto req1 = schemacpp::JsonView::parse(requests[0].body);
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req1.has_value());
  REQUIRE(req2.has_value());

  if (dialect == ProviderDialect::anthropic) {
    CHECK(requests[0].target == "/v1/messages");
    CHECK(requests[0].headers.contains("\r\nx-api-key: sk-ant-secret-key\r\n"));
    CHECK(req1->at_pointer("/tools/0/name")->string() == "lookup_status");
    CHECK(
        req1->at_pointer("/tools/0/input_schema/properties/order_id/type")->string() ==
        "integer");
    CHECK(req1->at_pointer("/tools/1/name")->string() == "shipping_eta");

    CHECK(req2->at_pointer("/messages/1/role")->string() == "assistant");
    CHECK(req2->at_pointer("/messages/1/content/0/id")->string() == "toolu_1");
    CHECK(req2->at_pointer("/messages/1/content/1/id")->string() == "toolu_2");
    CHECK(req2->at_pointer("/messages/2/role")->string() == "user");
    CHECK(req2->at_pointer("/messages/2/content/0/tool_use_id")->string() == "toolu_1");
    CHECK(req2->at_pointer("/messages/2/content/0/content")->string() ==
          "Out for delivery");
    CHECK(req2->at_pointer("/messages/2/content/1/tool_use_id")->string() == "toolu_2");
    CHECK(req2->at_pointer("/messages/2/content/1/content")->string() ==
          "Today by 6 PM");
  } else {
    CHECK(requests[0].target == "/v1/chat/completions");
    CHECK(req1->at_pointer("/tools/0/function/name")->string() == "lookup_status");
    CHECK(req1->at_pointer("/tools/1/function/name")->string() == "shipping_eta");

    CHECK(req2->at_pointer("/messages/2/role")->string() == "tool");
    CHECK(req2->at_pointer("/messages/2/tool_call_id")->string() == "call_1");
    CHECK(req2->at_pointer("/messages/2/content")->string() == "Out for delivery");
    CHECK(req2->at_pointer("/messages/3/role")->string() == "tool");
    CHECK(req2->at_pointer("/messages/3/tool_call_id")->string() == "call_2");
    CHECK(req2->at_pointer("/messages/3/content")->string() == "Today by 6 PM");
  }
}

TEST_CASE("both dialects deliver text deltas on caller thread before HTTP completes") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);

  ScriptedServer server;
  // Chunk 1 sends "Hello, " and pauses the HTTP response until the callback releases
  // it.
  server.enqueue(paused_two_delta_stream(dialect));

  auto agent = Agent::create(dialect_config(dialect, server));
  REQUIRE(agent.has_value());

  const auto caller_thread = std::this_thread::get_id();
  std::vector<std::string> deltas{};
  bool all_on_caller_thread = true;

  const auto reply = agent->run("Greet me", [&](const std::string_view delta) {
    if (std::this_thread::get_id() != caller_thread) {
      all_on_caller_thread = false;
    }
    deltas.emplace_back(delta);
    // Unblocking chunk 2 from inside the callback proves chunk 1 arrived while
    // HTTP was still open.
    if (deltas.size() == 1) {
      server.release();
    }
  });

  REQUIRE(reply.has_value());
  CHECK(all_on_caller_thread);
  CHECK(deltas == std::vector<std::string>{"Hello, ", "world!"});
  CHECK(reply->text == "Hello, world!");
  CHECK(server.requests().size() == 1);
  CHECK(agent->messages().size() == 2);
}

TEST_CASE("a dropped connection preserves streamed text but does not commit the turn") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);
  ScriptedServer server;
  server.enqueue({.body = paused_two_delta_stream(dialect).body, .disconnect = true});
  auto agent = Agent::create(dialect_config(dialect, server));
  REQUIRE(agent);

  std::string streamed;
  const auto reply =
      agent->run("Greet me", [&](std::string_view delta) { streamed += delta; });
  CHECK(streamed == "Hello, ");
  REQUIRE_FALSE(reply);
  CHECK(reply.error().category == ErrorCategory::network);
  CHECK(reply.error().retryable);
  CHECK(server.requests().size() == 1);
  CHECK(agent->messages().empty());
}

TEST_CASE("HTTP errors preserve provider details and classify rate and authentication "
          "failures") {
  ScriptedServer server;
  server.enqueue(
      {.status = 429,
       .body = R"({"error":{"type":"rate_limit_exceeded","message":"slow down"}})"});
  server.enqueue(
      {.status = 401,
       .body = R"({"error":{"type":"invalid_api_key","message":"bad key"}})"});
  server.enqueue(
      {.status = 401,
       .body =
           R"({"type":"error","error":{"type":"authentication_error","message":"bad key"}})"});

  auto openai =
      Agent::create(dialect_config(ProviderDialect::openai_compatible, server));
  REQUIRE(openai);
  const auto limited = openai->run("Question");
  REQUIRE_FALSE(limited);
  CHECK(limited.error().category == ErrorCategory::rate_limit);
  CHECK(limited.error().retryable);
  CHECK(limited.error().http_status == 429);
  CHECK(limited.error().provider_detail == "openai:rate_limit_exceeded");

  const auto invalid = openai->run("Question");
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error().category == ErrorCategory::authentication);
  CHECK_FALSE(invalid.error().retryable);
  CHECK(invalid.error().provider_detail == "openai:invalid_api_key");

  auto anthropic = Agent::create(dialect_config(ProviderDialect::anthropic, server));
  REQUIRE(anthropic);
  const auto unauthorized = anthropic->run("Question");
  REQUIRE_FALSE(unauthorized);
  CHECK(unauthorized.error().category == ErrorCategory::authentication);
  CHECK(unauthorized.error().provider_detail == "anthropic:authentication_error");
}

TEST_CASE(
    "both dialects preserve escapes in tool arguments, results and streamed text") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);
  constexpr std::string_view text = "line1\nline2\ttab \"quoted\" back\\slash";
  ScriptedServer server;
  server.enqueue(tool_stream_for(
      dialect, {{.id = R"(call_"a")", .name = "echo_city", .arguments = R"({
        "city": "Bos\tton \"MA\""
      })"}}));
  server.enqueue(text_stream_for(dialect, text));
  auto agent = Agent::create(dialect_config(dialect, server));
  REQUIRE(agent);
  REQUIRE(agent->tools().add<^^echo_city>());
  const auto reply = agent->run("Weather?");
  REQUIRE(reply);
  CHECK(reply->text == text);
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto follow_up = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(follow_up);
  const auto result = follow_up->at_pointer(dialect == ProviderDialect::anthropic
                                                ? "/messages/2/content/0/content"
                                                : "/messages/2/content");
  REQUIRE(result);
  CHECK(result->string() == "Bos\tton \"MA\"");
}

TEST_CASE("throwing text callback aborts safely without running tools, sending extra "
          "requests, or committing") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);

  ScopedTrace scope;
  ScriptedServer server;
  server.enqueue(text_stream_for(dialect, "Committed turn."));
  server.enqueue(tool_stream_for(
      dialect,
      {{.id = "call-1", .name = "lookup_status", .arguments = R"({"order_id":1042})"}},
      "Checking order..."));
  server.enqueue(tool_stream_for(
      dialect,
      {{.id = "call-2", .name = "lookup_status", .arguments = R"({"order_id":1042})"}},
      "Checking again..."));

  auto agent = Agent::create(dialect_config(dialect, server));
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^lookup_status>().has_value());

  REQUIRE(agent->run("First").has_value());
  REQUIRE(agent->messages().size() == 2);

  // 1) std::exception thrown by callback.
  const auto err1 = agent->run("Check order", [](const std::string_view) {
    throw std::runtime_error("stop streaming now");
  });
  REQUIRE(!err1.has_value());
  CHECK(err1.error().category == ErrorCategory::invalid_state);
  CHECK(err1.error().message.contains("stop streaming now"));
  CHECK(scope.trace.events.empty());
  CHECK(server.requests().size() == 2);
  CHECK(agent->messages().size() == 2);

  // 2) Non-std::exception thrown by callback.
  const auto err2 =
      agent->run("Check order again", [](const std::string_view) { throw 42; });
  REQUIRE(!err2.has_value());
  CHECK(err2.error().category == ErrorCategory::invalid_state);
  CHECK(scope.trace.events.empty());
  CHECK(server.requests().size() == 3);
  CHECK(agent->messages().size() == 2);

  // 3) Callback throws when SSE finish flushes a trailing data event without a blank
  // line.
  const std::string unterminated_delta =
      dialect == ProviderDialect::anthropic
          ? std::
                string{"event: message_start\n"
                       R"(data: {"type":"message_start","message":{"id":"msg_u","type":"message","role":"assistant","content":[],"model":"claude-test","stop_reason":null,"usage":{"input_tokens":2,"output_tokens":0}}})"
                       "\n\n"
                       "event: content_block_start\n"
                       R"(data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"
                       "\n\n"
                       "event: content_block_delta\n"
                       R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"flush-boom"}})"}
          : std::string{
                R"(data: {"id":"chatcmpl-u","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","content":"flush-boom"},"finish_reason":null}]})"};
  ScriptedServer finish_server;
  finish_server.enqueue(text_stream_for(dialect, "Committed."));
  finish_server.enqueue(unterminated_delta);
  auto finish_agent = Agent::create(dialect_config(dialect, finish_server));
  REQUIRE(finish_agent.has_value());
  REQUIRE(finish_agent->run("Before").has_value());
  REQUIRE(finish_agent->messages().size() == 2);

  const auto err3 = finish_agent->run("Flush", [](const std::string_view) {
    throw std::runtime_error("threw on finish flush");
  });
  REQUIRE(!err3.has_value());
  CHECK(err3.error().category == ErrorCategory::invalid_state);
  CHECK(err3.error().message.contains("threw on finish flush"));
  CHECK(finish_agent->messages().size() == 2);
}

TEST_CASE("both dialects support direct text, follow-up history, and reset") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);

  ScopedTrace scope;
  ScriptedServer server;
  server.enqueue(text_stream_for(dialect, "First answer."));
  server.enqueue(text_stream_for(dialect, "Follow-up answer."));
  server.enqueue(text_stream_for(dialect, "Fresh answer."));

  auto agent = Agent::create(dialect_config(dialect, server, "Be concise."));
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^lookup_status>().has_value());

  const auto r1 = agent->run("One");
  REQUIRE(r1.has_value());
  CHECK(r1->text == "First answer.");
  CHECK(scope.trace.events.empty());

  const auto r2 = agent->run("Two");
  REQUIRE(r2.has_value());
  CHECK(r2->text == "Follow-up answer.");
  CHECK(agent->messages().size() == 4);

  agent->reset();
  CHECK(agent->messages().empty());
  CHECK(agent->tools().contains("lookup_status"));

  const auto r3 = agent->run("Three");
  REQUIRE(r3.has_value());
  CHECK(r3->text == "Fresh answer.");
  CHECK(agent->messages().size() == 2);

  const auto requests = server.requests();
  REQUIRE(requests.size() == 3);
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  const auto req3 = schemacpp::JsonView::parse(requests[2].body);
  REQUIRE(req2.has_value());
  REQUIRE(req3.has_value());
  if (dialect == ProviderDialect::anthropic) {
    CHECK(req2->find("system")->string() == "Be concise.");
    CHECK(req2->find("messages")->size() == 3);
    CHECK(req3->find("system")->string() == "Be concise.");
    CHECK(req3->find("messages")->size() == 1);
    CHECK(req3->find("tools")->size() == 1);
  } else {
    CHECK(req2->find("messages")->size() == 4);
    CHECK(req3->find("messages")->size() == 2);
    CHECK(req3->find("tools")->size() == 1);
  }
}

TEST_CASE("Anthropic preserves intra-turn thinking and redacted_thinking, drops them "
          "from history, and prunes thinking after replaced arguments") {
  constexpr std::string_view open_thinking =
      R"({"type":"thinking","thinking":"","signature":""})";
  constexpr std::string_view open_text = R"({"type":"text","text":""})";
  const auto start = anthropic_event(
      R"({"type":"message_start","message":{"type":"message","role":"assistant","content":[],"stop_reason":null,"usage":{"input_tokens":5,"cache_read_input_tokens":10,"cache_creation_input_tokens":20,"output_tokens":1}}})");
  const auto end_tool =
      anthropic_event(
          R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":5}})") +
      anthropic_event(R"({"type":"message_stop"})");

  SECTION("preserves exact thinking positions within a turn and omits from committed "
          "history") {
    ScopedTrace scope;
    const std::string round1 =
        start +
        anthropic_block(0, open_thinking,
                        {R"({"type":"thinking_delta","thinking":"Step 1."})",
                         R"({"type":"signature_delta","signature":"sig-1"})"}) +
        anthropic_block(1, open_text, {}) +
        anthropic_block(2, R"({"type":"redacted_thinking","data":"cmVkYWN0ZWQ="})",
                        {}) +
        anthropic_block(3, open_text, {R"({"type":"text_delta","text":"Checking."})"}) +
        anthropic_block(
            4,
            R"({"type":"tool_use","id":"toolu_1","name":"lookup_status","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
        anthropic_block(5, open_thinking,
                        {R"({"type":"signature_delta","signature":"sig-2"})"}) +
        anthropic_block(
            6, R"({"type":"tool_use","id":"toolu_2","name":"shipping_eta","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
        end_tool;

    ScriptedServer server;
    server.enqueue(round1);
    server.enqueue(anthropic_text_stream("Done."));
    server.enqueue(anthropic_text_stream("Next turn."));

    auto agent = Agent::create(dialect_config(ProviderDialect::anthropic, server));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());
    REQUIRE(agent->tools().add<^^shipping_eta>().has_value());

    std::string streamed;
    const auto r1 =
        agent->run("Check 1042", [&](const std::string_view d) { streamed.append(d); });
    REQUIRE(r1.has_value());
    CHECK(streamed == "Checking.Done.");
    CHECK(r1->text == "Done.");
    CHECK(r1->usage.cached_input_tokens == 10);
    CHECK(r1->usage.cache_write_input_tokens == 20);
    CHECK(scope.trace.events == std::vector<std::string>{"status:1042", "eta:1042"});

    REQUIRE(agent->run("Follow up").has_value());

    const auto requests = server.requests();
    REQUIRE(requests.size() == 3);
    // Round 2 carries signed thinking & redacted_thinking in their exact slots.
    const auto req2 = schemacpp::JsonView::parse(requests[1].body);
    REQUIRE(req2.has_value());
    CHECK(req2->at_pointer("/messages/1/content/0/type")->string() == "thinking");
    CHECK(req2->at_pointer("/messages/1/content/0/signature")->string() == "sig-1");
    CHECK(req2->at_pointer("/messages/1/content/1/type")->string() ==
          "redacted_thinking");
    CHECK(req2->at_pointer("/messages/1/content/2/type")->string() == "text");
    CHECK(req2->at_pointer("/messages/1/content/2/text")->string() == "Checking.");
    CHECK(req2->at_pointer("/messages/1/content/3/id")->string() == "toolu_1");
    CHECK(req2->at_pointer("/messages/1/content/4/type")->string() == "thinking");
    CHECK(req2->at_pointer("/messages/1/content/4/signature")->string() == "sig-2");
    CHECK(req2->at_pointer("/messages/1/content/5/id")->string() == "toolu_2");

    // Next turn sends no thinking blocks at all.
    CHECK_FALSE(requests[2].body.contains("thinking"));
  }

  SECTION("drops thinking after a call whose duplicate-key arguments were replaced") {
    ScopedTrace scope;
    const std::string round1 =
        start +
        anthropic_block(0, open_thinking,
                        {R"({"type":"signature_delta","signature":"sig-before"})"}) +
        anthropic_block(
            1,
            R"({"type":"tool_use","id":"toolu_1","name":"lookup_status","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1,\"order_id\":2}"})"}) +
        anthropic_block(2, open_thinking,
                        {R"({"type":"signature_delta","signature":"sig-after"})"}) +
        anthropic_block(
            3, R"({"type":"tool_use","id":"toolu_2","name":"shipping_eta","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
        end_tool;

    ScriptedServer server;
    server.enqueue(round1);
    server.enqueue(anthropic_text_stream("Recovered."));

    auto agent = Agent::create(dialect_config(ProviderDialect::anthropic, server));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());
    REQUIRE(agent->tools().add<^^shipping_eta>().has_value());

    REQUIRE(agent->run("Go").has_value());
    // lookup_status was rejected for duplicate keys and never ran; shipping_eta ran
    // once.
    CHECK(scope.trace.events == std::vector<std::string>{"eta:1042"});
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[1].body.contains(R"("signature":"sig-before")"));
    CHECK_FALSE(requests[1].body.contains(R"("signature":"sig-after")"));
    CHECK(requests[1].body.contains(R"("is_error":true)"));
  }

  SECTION("large intra-turn thinking near max_conversation_bytes survives a second "
          "tool round and commits") {
    ScopedTrace scope;
    const std::string long_thinking(160, 't');
    const std::string round1 =
        start +
        anthropic_block(0, open_thinking,
                        {std::format(R"({{"type":"thinking_delta","thinking":"{}"}})",
                                     long_thinking),
                         R"({"type":"signature_delta","signature":"sig-big"})"}) +
        anthropic_block(
            1,
            R"({"type":"tool_use","id":"toolu_1","name":"lookup_status","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
        end_tool;
    const std::string round2 =
        start +
        anthropic_block(
            0,
            R"({"type":"tool_use","id":"toolu_2","name":"lookup_status","input":{}})",
            {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
        end_tool;

    ScriptedServer server;
    server.enqueue(round1);
    server.enqueue(round2);
    server.enqueue(anthropic_text_stream("Completed safely."));

    auto config = dialect_config(ProviderDialect::anthropic, server);
    config.limits.max_conversation_bytes = 220;
    auto agent = Agent::create(std::move(config));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());

    const auto reply = agent->run("Go.");
    REQUIRE(reply.has_value());
    CHECK(reply->text == "Completed safely.");
    CHECK(reply->tool_round_count == 2);
    CHECK(scope.trace.events == std::vector<std::string>{"status:1042", "status:1042"});
    CHECK(server.requests().size() == 3);
    CHECK(agent->messages().size() == 6);
  }

  SECTION("oversized cumulative thinking across rounds fails before dispatch") {
    ScopedTrace scope;
    const std::string chunk_thinking(120, 't');
    const auto round_with_thinking = [&](const std::string_view call_id) {
      return start +
             anthropic_block(
                 0, open_thinking,
                 {std::format(R"({{"type":"thinking_delta","thinking":"{}"}})",
                              chunk_thinking),
                  R"({"type":"signature_delta","signature":"sig-chunk"})"}) +
             anthropic_block(
                 1,
                 std::format(
                     R"({{"type":"tool_use","id":"{}","name":"lookup_status","input":{{}}}})",
                     call_id),
                 {R"({"type":"input_json_delta","partial_json":"{\"order_id\":1042}"})"}) +
             end_tool;
    };

    ScriptedServer server;
    server.enqueue(round_with_thinking("toolu_1"));
    server.enqueue(round_with_thinking("toolu_2"));

    auto config = dialect_config(ProviderDialect::anthropic, server);
    config.limits.max_conversation_bytes = 220;
    auto agent = Agent::create(std::move(config));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());

    const auto failed = agent->run("Go.");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().category == ErrorCategory::resource_limit);
    // Round 1 fit (129 <= 217) and ran once; round 2 pushed cumulative thinking to
    // 258 > 217 and failed before dispatching toolu_2.
    CHECK(scope.trace.events == std::vector<std::string>{"status:1042"});
    CHECK(server.requests().size() == 2);
    CHECK(agent->messages().empty());
  }
}

TEST_CASE("both dialects handle refusals, malformed input, truncation, and limits") {
  const auto dialect =
      GENERATE(ProviderDialect::openai_compatible, ProviderDialect::anthropic);
  CAPTURE(dialect);

  SECTION("refusal returns ErrorCategory::refused without mutating history") {
    ScriptedServer server;
    server.enqueue(text_stream_for(dialect, "Prior."));
    if (dialect == ProviderDialect::anthropic) {
      server.enqueue(anthropic_text_stream("", {}, "refusal"));
    } else {
      server.enqueue(openai_text_stream("No", "content_filter"));
    }

    auto agent = Agent::create(dialect_config(dialect, server));
    REQUIRE(agent.has_value());
    REQUIRE(agent->run("Hi").has_value());

    const auto refused = agent->run("Unsafe request");
    REQUIRE(!refused.has_value());
    CHECK(refused.error().category == ErrorCategory::refused);
    CHECK(agent->messages().size() == 2);
  }

  SECTION("malformed arguments and unknown tool never run functions and recover") {
    ScopedTrace scope;
    ScriptedServer server;
    server.enqueue(tool_stream_for(
        dialect,
        {{.id = "c-bad", .name = "lookup_status", .arguments = R"({"order_id":"bad"})"},
         {.id = "c-unk", .name = "no_such_tool", .arguments = R"({})"}}));
    server.enqueue(text_stream_for(dialect, "Fixed."));

    auto agent = Agent::create(dialect_config(dialect, server));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());

    const auto reply = agent->run("Try tools");
    REQUIRE(reply.has_value());
    CHECK(reply->text == "Fixed.");
    CHECK(scope.trace.events.empty());
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    if (dialect == ProviderDialect::anthropic) {
      const auto req2 = schemacpp::JsonView::parse(requests[1].body);
      REQUIRE(req2.has_value());
      CHECK(req2->at_pointer("/messages/2/content/0/is_error")->boolean() == true);
      CHECK(req2->at_pointer("/messages/2/content/1/is_error")->boolean() == true);
    }
  }

  SECTION("length-cut tool call fails with resource_limit without running tools") {
    ScopedTrace scope;
    ScriptedServer server;
    if (dialect == ProviderDialect::anthropic) {
      server.enqueue(anthropic_tool_stream({{.id = "c-cut",
                                             .name = "lookup_status",
                                             .arguments = R"({"order_id":1042})"}},
                                           "max_tokens"));
    } else {
      server.enqueue(openai_tool_stream({{.id = "c-cut",
                                          .name = "lookup_status",
                                          .arguments = R"({"order_id":1042})"}},
                                        "length"));
    }

    auto agent = Agent::create(dialect_config(dialect, server));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());

    const auto failed = agent->run("Check 1042");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().category == ErrorCategory::resource_limit);
    CHECK(scope.trace.events.empty());
    CHECK(agent->messages().empty());
  }

  SECTION("whole-batch call limit rejects before side effects on both dialects") {
    ScopedTrace scope;
    ScriptedServer server;
    server.enqueue(tool_stream_for(
        dialect,
        {{.id = "c1", .name = "lookup_status", .arguments = R"({"order_id":1042})"},
         {.id = "c2", .name = "shipping_eta", .arguments = R"({"order_id":1042})"}}));

    auto config = dialect_config(dialect, server);
    config.max_tool_calls_per_run = 1;
    auto agent = Agent::create(std::move(config));
    REQUIRE(agent.has_value());
    REQUIRE(agent->tools().add<^^lookup_status>().has_value());
    REQUIRE(agent->tools().add<^^shipping_eta>().has_value());

    const auto failed = agent->run("Both please");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().category == ErrorCategory::resource_limit);
    CHECK(scope.trace.events.empty());
    CHECK(server.requests().size() == 1);
    CHECK(agent->messages().empty());
  }
}

TEST_CASE("Anthropic schema_enforcement_failed and context_window_exceeded fail "
          "without running tools or committing") {
  ScopedTrace scope;
  ScriptedServer server;
  server.enqueue(anthropic_tool_stream({{.id = "c-schema",
                                         .name = "lookup_status",
                                         .arguments = R"({"order_id":1042})"}},
                                       "schema_enforcement_failed"));
  server.enqueue(anthropic_tool_stream(
      {{.id = "c-ctx", .name = "lookup_status", .arguments = R"({"order_id":1042})"}},
      "model_context_window_exceeded"));

  auto agent = Agent::create(dialect_config(ProviderDialect::anthropic, server));
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^lookup_status>().has_value());

  const auto err1 = agent->run("First");
  REQUIRE(!err1.has_value());
  CHECK(err1.error().category == ErrorCategory::protocol);
  CHECK(err1.error().provider_detail == "anthropic:schema_enforcement_failed");
  CHECK(scope.trace.events.empty());
  CHECK(agent->messages().empty());

  const auto err2 = agent->run("Second");
  REQUIRE(!err2.has_value());
  CHECK(err2.error().category == ErrorCategory::resource_limit);
  CHECK(err2.error().message.contains("context window"));
  CHECK(scope.trace.events.empty());
  CHECK(agent->messages().empty());
}

TEST_CASE("request IDs and diagnostics never expose secrets or unbounded body IDs on "
          "success or error") {
  constexpr std::string_view key = "sk-test-secret-987654";
  auto make_agent = [&](const ProviderDialect dialect, ScriptedServer& server) {
    auto config = dialect_config(dialect, server);
    config.api_key = std::string{key};
    auto agent = Agent::create(std::move(config));
    REQUIRE(agent.has_value());
    return std::move(*agent);
  };

  SECTION("Anthropic SSE error with control byte splitting key in request_id and "
          "provider_message redacts completely in error and describe()") {
    ScriptedServer server;
    server.enqueue("event: error\n"
                   "data: {\"type\":\"error\",\"error\":{\"type\":\"api_error\","
                   "\"message\":\"bad key sk-test-sec\\u0001ret-987654\"},"
                   "\"request_id\":\"req-sk-test-sec\\u0001ret-987654\"}\n\n");

    auto agent = make_agent(ProviderDialect::anthropic, server);
    const auto failed = agent.run("Hello");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().provider_request_id.empty());
    CHECK(failed.error().provider_message == "bad key [redacted]");
    const auto described = harness::describe(failed.error());
    CHECK_FALSE(described.contains(key));
    CHECK(described.contains("bad key [redacted]"));
  }

  SECTION("Anthropic SSE error with 20000-byte body request_id drops ID and bounds "
          "describe()") {
    ScriptedServer server;
    server.enqueue("event: error\n"
                   "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
                   "\"message\":\"busy\"},\"request_id\":\"" +
                   std::string(20'000, 'a') + "\"}\n\n");

    auto agent = make_agent(ProviderDialect::anthropic, server);
    const auto failed = agent.run("Hello");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().provider_request_id.empty());
    const auto described = harness::describe(failed.error());
    CHECK(described.size() < 256);
    CHECK(described.contains("busy"));
  }

  SECTION("Anthropic SSE error preserves safe body request_id") {
    ScriptedServer server;
    server.enqueue("event: error\n"
                   "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
                   "\"message\":\"retry\"},\"request_id\":\"req_safe-42.1\"}\n\n");

    auto agent = make_agent(ProviderDialect::anthropic, server);
    const auto failed = agent.run("Hello");
    REQUIRE(!failed.has_value());
    CHECK(failed.error().provider_request_id == "req_safe-42.1");
    CHECK(harness::describe(failed.error()).contains("request req_safe-42.1"));
  }

  SECTION("success path drops control-bearing, oversized, and key-bearing body and "
          "header request IDs while preserving safe IDs") {
    ScriptedServer server;
    // 1) Anthropic body request_id with control byte splitting the API key.
    server.enqueue(anthropic_text_stream("one", "req-sk-test-sec\x01ret-987654"));
    // 2) Anthropic body request_id oversized (20,000 bytes).
    server.enqueue(anthropic_text_stream("two", std::string(20'000, 'z')));
    // 3) Anthropic body request_id containing key directly.
    server.enqueue(
        anthropic_text_stream("three", std::string{"req-"} + std::string{key}));
    // 4) Safe Anthropic body request_id preserved.
    server.enqueue(anthropic_text_stream("four", "req_safe-body.9"));

    auto anthropic = make_agent(ProviderDialect::anthropic, server);
    const auto r1 = anthropic.run("1");
    REQUIRE(r1.has_value());
    CHECK(r1->provider_request_id.empty());

    const auto r2 = anthropic.run("2");
    REQUIRE(r2.has_value());
    CHECK(r2->provider_request_id.empty());

    const auto r3 = anthropic.run("3");
    REQUIRE(r3.has_value());
    CHECK(r3->provider_request_id.empty());

    const auto r4 = anthropic.run("4");
    REQUIRE(r4.has_value());
    CHECK(r4->provider_request_id == "req_safe-body.9");

    // 5) OpenAI HTTP header request-id containing key dropped; safe ID preserved.
    server.enqueue(openai_text_stream("five"), std::string{"hdr-"} + std::string{key});
    server.enqueue(openai_text_stream("six"), "req_openai_safe-7");

    auto openai = make_agent(ProviderDialect::openai_compatible, server);
    const auto r5 = openai.run("5");
    REQUIRE(r5.has_value());
    CHECK(r5->provider_request_id.empty());

    const auto r6 = openai.run("6");
    REQUIRE(r6.has_value());
    CHECK(r6->provider_request_id == "req_openai_safe-7");
  }

  SECTION("callback exception containing control-split secret is redacted before "
          "describe()") {
    ScriptedServer server;
    server.enqueue(openai_text_stream("hello"), "req_cb_1");

    auto agent = make_agent(ProviderDialect::openai_compatible, server);
    const auto failed = agent.run("Hello", [](std::string_view) {
      throw std::runtime_error("boom sk-test-sec\x01ret-987654");
    });
    REQUIRE(!failed.has_value());
    CHECK(failed.error().provider_request_id == "req_cb_1");
    CHECK_FALSE(failed.error().message.contains(key));
    CHECK(failed.error().message.contains("[redacted]"));
    CHECK_FALSE(harness::describe(failed.error()).contains(key));
  }
}
