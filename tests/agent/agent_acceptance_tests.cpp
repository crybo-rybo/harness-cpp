#include <catch2/catch_test_macros.hpp>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using harnesscpp::Agent;
using harnesscpp::AgentConfig;
using harnesscpp::ErrorCategory;
using harnesscpp::FinishReason;
using harnesscpp::ProviderDialect;
using harnesscpp::testing::openai_error_body;
using harnesscpp::testing::openai_text_stream;
using harnesscpp::testing::openai_tool_stream;
using harnesscpp::testing::ScriptedResponse;
using harnesscpp::testing::ScriptedServer;

struct OrderRecorder {
  int call_count{0};
  std::vector<int> order_ids{};
  std::vector<std::thread::id> threads{};
};

OrderRecorder* g_recorder = nullptr;

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  if (g_recorder != nullptr) {
    ++g_recorder->call_count;
    g_recorder->order_ids.push_back(order_id);
    g_recorder->threads.push_back(std::this_thread::get_id());
  }
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

struct ScopedRecorder {
  OrderRecorder recorder{};
  explicit ScopedRecorder() noexcept { g_recorder = &recorder; }
  ~ScopedRecorder() { g_recorder = nullptr; }
  ScopedRecorder(const ScopedRecorder&) = delete;
  ScopedRecorder& operator=(const ScopedRecorder&) = delete;
};

[[nodiscard]] ScriptedServer start_server() {
  auto server = ScriptedServer::create();
  REQUIRE(server.has_value());
  return std::move(*server);
}

[[nodiscard]] ScriptedResponse byte_chunked(const std::string_view body,
                                            std::string request_id = {}) {
  ScriptedResponse response{};
  if (!request_id.empty()) {
    response.headers.push_back({.name = "request-id", .value = std::move(request_id)});
  }
  response.body_chunks.reserve(body.size());
  for (const char byte : body) {
    response.body_chunks.emplace_back(1, byte);
  }
  return response;
}

[[nodiscard]] ScriptedResponse whole_response(std::string body,
                                              std::string request_id = {}) {
  ScriptedResponse response{.body_chunks = {std::move(body)}};
  if (!request_id.empty()) {
    response.headers.push_back({.name = "request-id", .value = std::move(request_id)});
  }
  return response;
}

constexpr std::string_view fragmented_order_1042_stream =
    R"(data: {"id":"chatcmpl-order-1","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":"call_order_1042","type":"function","function":{"name":"order_status","arguments":"{\"order_"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-order-1","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"id\":10"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-order-1","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"42}"}}]},"finish_reason":null}]}

data: {"id":"chatcmpl-order-1","object":"chat.completion.chunk","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]}

data: {"id":"chatcmpl-order-1","object":"chat.completion.chunk","choices":[],"usage":{"prompt_tokens":12,"completion_tokens":7,"total_tokens":19}}

data: [DONE]

)";

} // namespace

TEST_CASE("acceptance: reflected order_status tool runs once on caller thread across "
          "fragmented stream") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(byte_chunked(fragmented_order_1042_stream, "req-tool-round"));
  server.enqueue(byte_chunked(
      openai_text_stream("Order 1042 is on its way.", "chatcmpl-order-2", 25, 9),
      "req-final"));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto caller_thread = std::this_thread::get_id();
  const auto reply = agent->run("Where is order 1042?");
  REQUIRE(reply.has_value());

  // Final distinct sentence from server and accumulated usage/counts.
  CHECK(reply->text == "Order 1042 is on its way.");
  CHECK(reply->finish_reason == FinishReason::completed);
  CHECK(reply->provider_request_id == "req-final");
  CHECK(reply->tool_round_count == 1);
  CHECK(reply->tool_call_count == 1);
  CHECK(reply->usage.input_tokens == 37);
  CHECK(reply->usage.output_tokens == 16);

  // Reflected function ran exactly once with integer 1042 on run()'s caller thread.
  CHECK(scope.recorder.call_count == 1);
  CHECK(scope.recorder.order_ids == std::vector<int>{1042});
  CHECK(scope.recorder.threads == std::vector<std::thread::id>{caller_thread});

  // Exactly two HTTP requests: initial tool request + follow-up with tool result.
  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  CHECK(server.remaining() == 0);

  // Request 1: reflected schema for order_status with required integer order_id.
  CHECK(requests[0].method == "POST");
  CHECK(requests[0].target == "/v1/chat/completions");
  const auto req1 = schemacpp::JsonView::parse(requests[0].body);
  REQUIRE(req1.has_value());
  const auto tools = req1->find("tools");
  REQUIRE(tools.has_value());
  REQUIRE(tools->is_array());
  REQUIRE(tools->size() == 1);
  const auto tool0 = tools->at(0);
  REQUIRE(tool0.has_value());
  CHECK(tool0->at_pointer("/type")->string() == "function");
  CHECK(tool0->at_pointer("/function/name")->string() == "order_status");
  CHECK(tool0->at_pointer("/function/description")->string() == "Track an order");
  CHECK(tool0->at_pointer("/function/parameters/type")->string() == "object");
  CHECK(tool0->at_pointer("/function/parameters/properties/order_id/type")->string() ==
        "integer");
  const auto required = tool0->at_pointer("/function/parameters/required");
  REQUIRE(required.has_value());
  REQUIRE(required->is_array());
  bool found_order_id = false;
  for (const auto& entry : required->elements()) {
    if (entry.string() == "order_id") {
      found_order_id = true;
    }
  }
  CHECK(found_order_id);

  // Request 2: carries "Out for delivery" with original call ID.
  CHECK(requests[1].method == "POST");
  CHECK(requests[1].target == "/v1/chat/completions");
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req2.has_value());
  const auto messages = req2->find("messages");
  REQUIRE(messages.has_value());
  REQUIRE(messages->is_array());
  REQUIRE(messages->size() == 3);
  CHECK(messages->at(0)->at_pointer("/role")->string() == "user");
  CHECK(messages->at(0)->at_pointer("/content")->string() == "Where is order 1042?");
  CHECK(messages->at(1)->at_pointer("/role")->string() == "assistant");
  CHECK(messages->at(1)->at_pointer("/tool_calls/0/id")->string() == "call_order_1042");
  CHECK(messages->at(1)->at_pointer("/tool_calls/0/function/name")->string() ==
        "order_status");
  CHECK(messages->at(2)->at_pointer("/role")->string() == "tool");
  CHECK(messages->at(2)->at_pointer("/tool_call_id")->string() == "call_order_1042");
  CHECK(messages->at(2)->at_pointer("/content")->string() == "Out for delivery");

  // Committed history holds the whole completed exchange.
  CHECK(agent->messages().size() == 4);
}

TEST_CASE("acceptance: direct text answer uses one request and invokes no tools") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(whole_response(
      openai_text_stream("Hello without tools.", "chatcmpl-direct", 5, 4),
      "req-direct"));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto reply = agent->run("Say hello.");
  REQUIRE(reply.has_value());
  CHECK(reply->text == "Hello without tools.");
  CHECK(reply->finish_reason == FinishReason::completed);
  CHECK(reply->provider_request_id == "req-direct");
  CHECK(reply->tool_round_count == 0);
  CHECK(reply->tool_call_count == 0);
  CHECK(scope.recorder.call_count == 0);

  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  CHECK(agent->messages().size() == 2);
}

TEST_CASE("direct text answer without registered tools omits tools field") {
  auto server = start_server();
  server.enqueue(whole_response(openai_text_stream("Plain reply.")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());

  const auto reply = agent->run("Hi");
  REQUIRE(reply.has_value());
  CHECK(reply->text == "Plain reply.");

  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  const auto body = schemacpp::JsonView::parse(requests[0].body);
  REQUIRE(body.has_value());
  CHECK(!body->find("tools").has_value());
}

TEST_CASE("invalid tool arguments never invoke the function and send a diagnostic") {
  ScopedRecorder scope;
  auto server = start_server();
  // Round 1: wrong type for order_id (string instead of integer).
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-bad-type",
       .name = "order_status",
       .arguments = R"({"order_id":"oops"})"},
  })));
  // Round 2: malformed JSON arguments.
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-bad-json", .name = "order_status", .arguments = R"({"order_id":)"},
  })));
  // Round 3: model recovers with valid call.
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-good", .name = "order_status", .arguments = R"({"order_id":1042})"},
  })));
  // Round 4: final answer.
  server.enqueue(whole_response(openai_text_stream("Recovered: Out for delivery.")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto reply = agent->run("Where is order 1042?");
  REQUIRE(reply.has_value());
  CHECK(reply->text == "Recovered: Out for delivery.");
  CHECK(scope.recorder.call_count == 1);
  CHECK(scope.recorder.order_ids == std::vector<int>{1042});

  const auto requests = server.requests();
  REQUIRE(requests.size() == 4);
  // Check second request carries error diagnostic for call-bad-type.
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req2.has_value());
  CHECK(req2->at_pointer("/messages/2/role")->string() == "tool");
  CHECK(req2->at_pointer("/messages/2/tool_call_id")->string() == "call-bad-type");
  CHECK(req2->at_pointer("/messages/2/content")->string()->contains("error"));
  // Check third request carries error diagnostic for call-bad-json and replaced {}.
  const auto req3 = schemacpp::JsonView::parse(requests[2].body);
  REQUIRE(req3.has_value());
  CHECK(req3->at_pointer("/messages/3/tool_calls/0/function/arguments")->string() ==
        "{}");
  CHECK(req3->at_pointer("/messages/4/tool_call_id")->string() == "call-bad-json");
  CHECK(req3->at_pointer("/messages/4/content")->string()->contains("error"));
}

TEST_CASE(
    "unknown tool name never invokes registered functions and returns diagnostic") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-unknown",
       .name = "cancel_order",
       .arguments = R"({"order_id":1042})"},
  })));
  server.enqueue(whole_response(openai_text_stream("I cannot cancel orders.")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto reply = agent->run("Cancel order 1042");
  REQUIRE(reply.has_value());
  CHECK(reply->text == "I cannot cancel orders.");
  CHECK(scope.recorder.call_count == 0);

  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req2.has_value());
  CHECK(req2->at_pointer("/messages/2/tool_call_id")->string() == "call-unknown");
  CHECK(req2->at_pointer("/messages/2/content")->string()->contains("order_status"));
}

TEST_CASE("truncated stream and length-cut tool call fail without invoking tools or "
          "changing history") {
  ScopedRecorder scope;
  auto server = start_server();

  // 1) Incomplete stream missing [DONE].
  const std::string incomplete_stream =
      R"(data: {"id":"chatcmpl-cut","object":"chat.completion.chunk","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":"call-cut","type":"function","function":{"name":"order_status","arguments":"{\"order_id\":1042}"}}]},"finish_reason":null}]})"
      "\n\n";
  server.enqueue(whole_response(incomplete_stream));

  // 2) Tool call cut short by finish_reason = "length".
  std::string length_cut = openai_tool_stream({
      {.id = "call-len", .name = "order_status", .arguments = R"({"order_id":1042})"},
  });
  const auto pos = length_cut.find(R"("finish_reason":"tool_calls")");
  REQUIRE(pos != std::string::npos);
  length_cut.replace(pos, std::string_view{R"("finish_reason":"tool_calls")"}.size(),
                     R"("finish_reason":"length")");
  server.enqueue(whole_response(std::move(length_cut)));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto err1 = agent->run("Check order 1042");
  REQUIRE(!err1.has_value());
  CHECK(err1.error().category == ErrorCategory::protocol);
  CHECK(scope.recorder.call_count == 0);
  CHECK(agent->messages().empty());

  const auto err2 = agent->run("Check order 1042 again");
  REQUIRE(!err2.has_value());
  CHECK(err2.error().category == ErrorCategory::resource_limit);
  CHECK(scope.recorder.call_count == 0);
  CHECK(agent->messages().empty());
}

TEST_CASE("failure after a tool runs rolls back history and redacts api_key") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-1", .name = "order_status", .arguments = R"({"order_id":1042})"},
  })));
  server.enqueue({
      .status = 500,
      .body_chunks =
          {R"({"error":{"type":"server_error","message":"failed with key sk-secret-token-999"}})"},
  });

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .api_key = "sk-secret-token-999",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto failed = agent->run("Where is order 1042?");
  REQUIRE(!failed.has_value());
  CHECK(failed.error().category == ErrorCategory::network);
  CHECK(failed.error().http_status == 500);
  CHECK(failed.error().provider_message.find("sk-secret-token-999") ==
        std::string::npos);
  CHECK(failed.error().provider_message.find("[redacted]") != std::string::npos);
  CHECK(scope.recorder.call_count == 1);
  CHECK(agent->messages().empty());
}

TEST_CASE("tool round limit fails cleanly and preserves committed history") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-r1", .name = "order_status", .arguments = R"({"order_id":1042})"},
  })));
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-r2", .name = "order_status", .arguments = R"({"order_id":1042})"},
  })));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
      .max_tool_rounds = 1,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto failed = agent->run("Keep checking 1042");
  REQUIRE(!failed.has_value());
  CHECK(failed.error().category == ErrorCategory::max_tool_rounds);
  CHECK(scope.recorder.call_count == 1);
  CHECK(agent->messages().empty());
}

TEST_CASE("follow-up run keeps history and reset clears it while keeping tools and "
          "system prompt") {
  auto server = start_server();
  server.enqueue(whole_response(openai_text_stream("First reply.")));
  server.enqueue(whole_response(openai_text_stream("Second reply.")));
  server.enqueue(whole_response(openai_text_stream("Fresh reply.")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
      .system_prompt = "Be concise.",
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  REQUIRE(agent->run("First question").has_value());
  REQUIRE(agent->run("Second question").has_value());
  CHECK(agent->messages().size() == 4);

  agent->reset();
  CHECK(agent->messages().empty());
  CHECK(agent->tools().contains("order_status"));
  REQUIRE(agent->run("Fresh question").has_value());
  CHECK(agent->messages().size() == 2);

  const auto requests = server.requests();
  REQUIRE(requests.size() == 3);
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req2.has_value());
  // system + first user + first assistant + second user = 4 messages.
  REQUIRE(req2->find("messages")->size() == 4);
  CHECK(req2->at_pointer("/messages/0/role")->string() == "system");
  CHECK(req2->at_pointer("/messages/0/content")->string() == "Be concise.");

  const auto req3 = schemacpp::JsonView::parse(requests[2].body);
  REQUIRE(req3.has_value());
  // After reset: system + fresh user = 2 messages, and tools still present.
  REQUIRE(req3->find("messages")->size() == 2);
  CHECK(req3->at_pointer("/messages/0/content")->string() == "Be concise.");
  CHECK(req3->find("tools")->size() == 1);
}

TEST_CASE("empty stop response and tool_calls finish without calls return protocol "
          "error without mutating prior history") {
  auto server = start_server();
  // Establish committed prior history first.
  server.enqueue(whole_response(openai_text_stream("Initial reply.")));
  // 1) Empty stop response (content delta is empty string, dropped as empty block).
  server.enqueue(whole_response(openai_text_stream("")));
  // 2) Text response claiming finish_reason = "tool_calls" with no tool calls.
  server.enqueue(whole_response(
      openai_text_stream("Let me check.", "chatcmpl-no-calls", 4, 2, "tool_calls")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto first = agent->run("Hello");
  REQUIRE(first.has_value());
  REQUIRE(agent->messages().size() == 2);

  const auto empty_stop = agent->run("Say nothing");
  REQUIRE(!empty_stop.has_value());
  CHECK(empty_stop.error().category == ErrorCategory::protocol);
  CHECK(agent->messages().size() == 2);

  const auto missing_calls = agent->run("Pretend to call a tool");
  REQUIRE(!missing_calls.has_value());
  CHECK(missing_calls.error().category == ErrorCategory::protocol);
  CHECK(agent->messages().size() == 2);
}

TEST_CASE("batch exceeding remaining max_tool_calls_per_run fails before any side "
          "effects, follow-up, or commit") {
  ScopedRecorder scope;
  auto server = start_server();
  // Establish prior committed history.
  server.enqueue(whole_response(openai_text_stream("Baseline.")));
  // Single response requesting two valid calls when max_tool_calls_per_run == 1.
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-1", .name = "order_status", .arguments = R"({"order_id":1042})"},
      {.id = "call-2", .name = "order_status", .arguments = R"({"order_id":1043})"},
  })));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
      .max_tool_calls_per_run = 1,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  REQUIRE(agent->run("Start").has_value());
  REQUIRE(agent->messages().size() == 2);

  const auto failed = agent->run("Check two orders");
  REQUIRE(!failed.has_value());
  CHECK(failed.error().category == ErrorCategory::resource_limit);
  // No handler in the batch ran, no follow-up request was sent, and history stayed
  // intact.
  CHECK(scope.recorder.call_count == 0);
  CHECK(server.requests().size() == 2);
  CHECK(agent->messages().size() == 2);
}

TEST_CASE("text follow-up after reaching exact max_tool_calls_per_run succeeds") {
  ScopedRecorder scope;
  auto server = start_server();
  server.enqueue(whole_response(openai_tool_stream({
      {.id = "call-exact", .name = "order_status", .arguments = R"({"order_id":1042})"},
  })));
  server.enqueue(whole_response(openai_text_stream("Order 1042 is out for delivery.")));

  auto agent = Agent::create({
      .base_url = server.url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = ProviderDialect::openai_compatible,
      .max_tool_calls_per_run = 1,
  });
  REQUIRE(agent.has_value());
  REQUIRE(agent->tools().add<^^order_status>().has_value());

  const auto reply = agent->run("Where is order 1042?");
  REQUIRE(reply.has_value());
  CHECK(reply->text == "Order 1042 is out for delivery.");
  CHECK(reply->tool_round_count == 1);
  CHECK(reply->tool_call_count == 1);
  CHECK(scope.recorder.call_count == 1);
  CHECK(agent->messages().size() == 4);

  const auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  const auto req2 = schemacpp::JsonView::parse(requests[1].body);
  REQUIRE(req2.has_value());
  CHECK(req2->find("tool_choice")->string() == "none");
}

TEST_CASE("Agent::create validates config and defaults TLS verification on") {
  const AgentConfig defaults{};
  CHECK(defaults.tls_verify_peer);
  CHECK(defaults.max_tool_calls_per_run > 0);

  const auto bad_url = Agent::create({.base_url = "ftp://example.com", .model = "m"});
  REQUIRE(!bad_url.has_value());
  CHECK(bad_url.error().category == ErrorCategory::invalid_config);

  const auto no_model =
      Agent::create({.base_url = "http://127.0.0.1:8080", .model = ""});
  REQUIRE(!no_model.has_value());
  CHECK(no_model.error().category == ErrorCategory::invalid_config);

  const auto zero_rounds = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .model = "m",
      .max_tool_rounds = 0,
  });
  REQUIRE(!zero_rounds.has_value());
  CHECK(zero_rounds.error().category == ErrorCategory::invalid_config);

  const auto zero_calls = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .model = "m",
      .max_tool_calls_per_run = 0,
  });
  REQUIRE(!zero_calls.has_value());
  CHECK(zero_calls.error().category == ErrorCategory::invalid_config);

  // Anthropic-specific config rules.
  const auto valid_anthropic = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
  });
  CHECK(valid_anthropic.has_value());

  const auto missing_key = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
  });
  REQUIRE(!missing_key.has_value());
  CHECK(missing_key.error().category == ErrorCategory::invalid_config);

  const auto disabled_reasoning = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
      .reasoning_mode = harnesscpp::ReasoningMode::disabled,
  });
  REQUIRE(!disabled_reasoning.has_value());
  CHECK(disabled_reasoning.error().category == ErrorCategory::invalid_config);

  const auto anthropic_seed = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
      .sampling = {.seed = 42},
  });
  REQUIRE(!anthropic_seed.has_value());
  CHECK(anthropic_seed.error().category == ErrorCategory::invalid_config);

  const auto anthropic_temp = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
      .sampling = {.temperature = 1.5},
  });
  REQUIRE(!anthropic_temp.has_value());
  CHECK(anthropic_temp.error().category == ErrorCategory::invalid_config);

  const auto anthropic_zero_top_p = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
      .sampling = {.top_p = 0.0},
  });
  REQUIRE(!anthropic_zero_top_p.has_value());
  CHECK(anthropic_zero_top_p.error().category == ErrorCategory::invalid_config);

  const auto anthropic_no_max_tokens = Agent::create({
      .base_url = "http://127.0.0.1:8080",
      .api_key = "anthropic-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
      .sampling = {.max_tokens = std::nullopt},
  });
  REQUIRE(!anthropic_no_max_tokens.has_value());
  CHECK(anthropic_no_max_tokens.error().category == ErrorCategory::invalid_config);
}
