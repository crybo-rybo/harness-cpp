#include "support/harness_test_support.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cctype>
#include <chrono>
#include <harnesscpp/harnesscpp.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// The HTTP surface of a turn: the request a provider receives, and how each
// kind of response reaches the public terminal channel.
using namespace std::chrono_literals;
using namespace harnesscpp::test_support;

namespace {

const std::string successful_stream =
    anthropic_text_stream("Hello from curl.", "msg_curl", {}, 7, 4);

const std::string openai_successful_stream =
    openai_text_stream("Hello from OpenAI-compatible curl.", "chatcmpl-curl", 8, 5);

[[nodiscard]] harnesscpp::Config curl_config() {
  auto config = test_config();
  config.api_key = "curl-integration-key";
  config.timeouts.connect = 500ms;
  config.timeouts.idle = 2s;
  // No total bound: held transfers are ended by cancellation or destruction.
  config.timeouts.transfer = std::nullopt;
  return config;
}

[[nodiscard]] harnesscpp::Config openai_curl_config() {
  auto config = curl_config();
  config.dialect = harnesscpp::ProviderDialect::openai_compatible;
  return config;
}

[[nodiscard]] bool equal_ignoring_case(const std::string_view left,
                                       const std::string_view right) {
  return std::ranges::equal(left, right, [](const char lhs, const char rhs) {
    return std::tolower(static_cast<unsigned char>(lhs)) ==
           std::tolower(static_cast<unsigned char>(rhs));
  });
}

// The value of the request header `name`, which HTTP compares without case.
[[nodiscard]] std::optional<std::string>
header(const harnesscpp::testing::CapturedRequest& request,
       const std::string_view name) {
  const auto found = std::ranges::find_if(request.headers, [name](const auto& entry) {
    return equal_ignoring_case(entry.name, name);
  });
  if (found == request.headers.end()) {
    return std::nullopt;
  }
  return found->value;
}

[[nodiscard]] harnesscpp::testing::CapturedRequest
only_request(const ScriptedServer& server) {
  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  return requests.front();
}

} // namespace

TEST_CASE("public Harness completes an Anthropic SSE turn through Curl") {
  auto config = curl_config();
  config.extra_headers.push_back({.name = "X-Harnesscpp-Test", .value = "captured"});
  auto fixture = make_harness_fixture(
      config, {scripted_response(successful_stream, "req-curl-public")});
  auto conversation = unwrap(
      harnesscpp::Conversation::create({.system_prompt = "Use the public Curl path."}));

  const auto completion =
      fixture.harness.send_and_wait(conversation, "Question from app");

  REQUIRE(completion);
  CHECK(completion->text == "Hello from curl.");
  CHECK(completion->finish_reason == harnesscpp::FinishReason::completed);
  CHECK(completion->usage.input_tokens == 7);
  CHECK(completion->usage.output_tokens == 4);
  CHECK(completion->attempt_count == 1);
  CHECK(completion->provider_request_id == "req-curl-public");
  CHECK(conversation.message_count() == 2);

  const auto request = only_request(fixture.server);
  CHECK(request.method == "POST");
  CHECK(request.target == "/v1/messages");
  CHECK(header(request, "content-type") == "application/json");
  CHECK(header(request, "accept") == "text/event-stream");
  CHECK(header(request, "x-api-key") == "curl-integration-key");
  CHECK(header(request, "anthropic-version") == "2023-06-01");
  // A captured request keeps each header name as it was sent.
  CHECK(std::ranges::any_of(request.headers, [](const auto& entry) {
    return entry.name == "X-Harnesscpp-Test" && entry.value == "captured";
  }));
  CHECK(request.body.find(R"("model":"test-model")") != std::string::npos);
  CHECK(request.body.find(R"("stream":true)") != std::string::npos);
  CHECK(request.body.find("Question from app") != std::string::npos);
  CHECK(request.body.find("Use the public Curl path.") != std::string::npos);
}

TEST_CASE("public Harness completes an OpenAI-compatible SSE turn through Curl") {
  auto fixture = make_harness_fixture(
      openai_curl_config(),
      {{
          .headers = {{.name = "x-request-id", .value = "req-openai-curl"}},
          .body_chunks = {openai_successful_stream},
      }});
  auto conversation = unwrap(
      harnesscpp::Conversation::create({.system_prompt = "Use the compatible API."}));

  const auto completion =
      fixture.harness.send_and_wait(conversation, "Question from compatible app");

  REQUIRE(completion);
  CHECK(completion->text == "Hello from OpenAI-compatible curl.");
  CHECK(completion->finish_reason == harnesscpp::FinishReason::completed);
  CHECK(completion->usage.input_tokens == 8);
  CHECK(completion->usage.output_tokens == 5);
  CHECK(completion->provider_request_id == "req-openai-curl");
  CHECK(conversation.message_count() == 2);

  const auto request = only_request(fixture.server);
  CHECK(request.method == "POST");
  CHECK(request.target == "/v1/chat/completions");
  CHECK(header(request, "content-type") == "application/json");
  CHECK(header(request, "accept") == "text/event-stream");
  CHECK(header(request, "authorization") == "Bearer curl-integration-key");
  CHECK(std::ranges::none_of(request.headers, [](const auto& entry) {
    return equal_ignoring_case(entry.name.substr(0, 10), "anthropic-");
  }));
  CHECK(request.body.find(R"("model":"test-model")") != std::string::npos);
  CHECK(request.body.find(R"("stream":true)") != std::string::npos);
  CHECK(request.body.find(R"("include_usage":true)") != std::string::npos);
  CHECK(request.body.find("Question from compatible app") != std::string::npos);
  CHECK(request.body.find("Use the compatible API.") != std::string::npos);
}

TEST_CASE("non-success HTTP status cannot publish an SSE-shaped body") {
  auto fixture = make_harness_fixture(
      curl_config(), {{
                         .status = 302,
                         .headers =
                             {
                                 {.name = "Content-Type", .value = "text/event-stream"},
                                 {.name = "Location", .value = "/redirected"},
                                 {.name = "request-id", .value = "req-redirect"},
                             },
                         .body_chunks = {successful_stream},
                     }});
  std::string streamed;
  std::optional<harnesscpp::Error> error;
  bool completed = false;
  auto turn = fixture.harness.send(
      fixture.conversation, "Do not follow this body",
      {
          .on_text_delta =
              [&streamed](const std::string_view delta) { streamed.append(delta); },
          .on_finished =
              [&completed,
               &error](harnesscpp::Result<harnesscpp::Completion> finished) {
                if (finished) {
                  completed = true;
                } else {
                  error = std::move(finished.error());
                }
              },
      });
  REQUIRE(turn);

  REQUIRE(pump_until(fixture.harness, [&] { return error.has_value() || completed; }));
  REQUIRE(error);
  CHECK(error->category == harnesscpp::ErrorCategory::protocol);
  CHECK(error->provider_request_id == "req-redirect");
  CHECK(streamed.empty());
  CHECK_FALSE(completed);
  CHECK(fixture.conversation.empty());
}

TEST_CASE("HTTP rejection surfaces status and sanitized provider detail through the "
          "public API") {
  constexpr auto anthropic_error_body =
      std::string_view{R"({"type":"error","error":{"type":"not_found_error",)"
                       R"("message":"private-provider-message"}})"};
  auto fixture = make_harness_fixture(
      curl_config(),
      {{
          .status = 404,
          .headers = {{.name = "request-id", .value = "req-missing-model"}},
          .body_chunks = {std::string{anthropic_error_body}},
      }});
  const auto completion = fixture.harness.send_and_wait(
      fixture.conversation, "Ask a model that does not exist");

  REQUIRE_FALSE(completion);
  const auto& error = completion.error();
  CHECK(error.category == harnesscpp::ErrorCategory::protocol);
  CHECK(error.http_status == 404);
  CHECK(error.provider_detail == "anthropic:not_found_error");
  CHECK(error.provider_request_id == "req-missing-model");
  CHECK(error.message.find("private-provider-message") == std::string::npos);
  CHECK(fixture.conversation.empty());
}

TEST_CASE("OpenAI HTTP rejection surfaces its own dialect namespace") {
  constexpr auto openai_error_body =
      std::string_view{R"({"error":{"message":"private-provider-message",)"
                       R"("type":"invalid_request_error","code":"model_not_found"}})"};
  auto fixture = make_harness_fixture(
      openai_curl_config(),
      {{
          .status = 404,
          .headers = {{.name = "x-request-id", .value = "req-openai-missing"}},
          .body_chunks = {std::string{openai_error_body}},
      }});

  const auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "Ask for a bad model");

  REQUIRE_FALSE(completion);
  CHECK(completion.error().category == harnesscpp::ErrorCategory::protocol);
  CHECK(completion.error().http_status == 404);
  CHECK(completion.error().provider_detail == "openai:invalid_request_error");
  CHECK(completion.error().provider_request_id == "req-openai-missing");
  CHECK(completion.error().message.find("private-provider-message") ==
        std::string::npos);
  CHECK(fixture.conversation.empty());
}

TEST_CASE("production SSE errors preserve safe provider correlation") {
  constexpr auto error_stream = std::string_view{
      "event: error\n"
      "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
      "\"message\":\"private-provider-message\"},\"request_id\":\"req-body\"}\n\n"};
  auto fixture = make_harness_fixture(curl_config(), {scripted_response(error_stream)});

  const auto completion =
      fixture.harness.send_and_wait(fixture.conversation, "Return a provider error");

  REQUIRE_FALSE(completion);
  CHECK(completion.error().category == harnesscpp::ErrorCategory::network);
  CHECK(completion.error().retryable);
  CHECK(completion.error().message == "Anthropic stream returned an error");
  CHECK(completion.error().provider_detail == "anthropic:overloaded_error");
  CHECK(completion.error().provider_request_id == "req-body");
  CHECK(completion.error().message.find("private-provider-message") ==
        std::string::npos);
  CHECK(completion.error().turn_id.has_value());
  CHECK(completion.error().attempt == 1);
  CHECK(fixture.conversation.empty());
}

TEST_CASE("mid-stream Curl errors preserve actionable inner diagnostics") {
  SECTION("oversized SSE event reports the SSE byte limit diagnostic") {
    auto config = curl_config();
    config.limits.max_sse_event_bytes = 64;
    const std::string oversized_event =
        "event: content_block_delta\ndata: " + std::string(128, 'x') + "\n\n";
    auto fixture = make_harness_fixture(config, {scripted_response(oversized_event)});

    const auto completion =
        fixture.harness.send_and_wait(fixture.conversation, "Exceed SSE limit");

    REQUIRE_FALSE(completion);
    CHECK(completion.error().category == harnesscpp::ErrorCategory::resource_limit);
    CHECK(completion.error().message == "SSE event exceeds the configured byte limit");
    CHECK(fixture.conversation.empty());
  }

  SECTION("malformed JSON SSE chunk reports the codec parse diagnostic") {
    constexpr auto malformed_stream =
        std::string_view{"event: message_start\ndata: {not valid json\n\n"};
    auto fixture =
        make_harness_fixture(curl_config(), {scripted_response(malformed_stream)});

    const auto completion =
        fixture.harness.send_and_wait(fixture.conversation, "Send malformed SSE");

    REQUIRE_FALSE(completion);
    CHECK(completion.error().category == harnesscpp::ErrorCategory::protocol);
    CHECK(completion.error().message.starts_with("Anthropic SSE data:"));
    CHECK(completion.error().message.find("not valid json") == std::string::npos);
    CHECK(fixture.conversation.empty());
  }
}

TEST_CASE(
    "Harness destruction aborts and joins a held Curl transfer within its bound") {
  auto server = start_server();
  server.enqueue({.body_chunks = {successful_stream}, .hold = true});
  auto config = curl_config();
  config.base_url = server.url();
  std::optional<harnesscpp::Harness> harness{
      unwrap(harnesscpp::Harness::create(config))};
  auto conversation = unwrap(harnesscpp::Conversation::create());
  bool callback_fired = false;
  auto turn = harness->send(
      conversation, "Destroy this Harness",
      {
          .on_text_delta =
              [&callback_fired](std::string_view) { callback_fired = true; },
          .on_finished =
              [&callback_fired](harnesscpp::Result<harnesscpp::Completion>) {
                callback_fired = true;
              },
      });
  REQUIRE(turn);
  REQUIRE(server.wait_for_request(1));

  const auto started = std::chrono::steady_clock::now();
  harness.reset();
  const auto elapsed = std::chrono::steady_clock::now() - started;

  // Promptness is the progress-callback wiring's job; this bound only guards
  // against a hang, so a loaded TSan runner cannot flake it.
  CHECK(elapsed < 5s);
  CHECK_FALSE(callback_fired);
  CHECK(conversation.empty());
}
