// ScriptedServer exercised through the public synchronous Agent API only.

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using harnesscpp::Agent;
using harnesscpp::AgentConfig;
using harnesscpp::ErrorCategory;
using harnesscpp::ProviderDialect;
using harnesscpp::testing::ScriptedResponse;
using harnesscpp::testing::ScriptedServer;

static_assert(std::is_move_constructible_v<ScriptedServer>);
static_assert(!std::is_copy_constructible_v<ScriptedServer>);

namespace {

std::string* g_observed_city = nullptr;

[[= schemacpp::tool{"Look up a city"}]] std::string lookup(std::string city) {
  if (g_observed_city != nullptr) {
    *g_observed_city = std::move(city);
  }
  return "sunny";
}

[[nodiscard]] ScriptedServer start_server() {
  auto server = ScriptedServer::create();
  REQUIRE(server);
  return std::move(*server);
}

[[nodiscard]] AgentConfig
server_config(const ScriptedServer& server,
              const ProviderDialect dialect = ProviderDialect::anthropic) {
  return AgentConfig{
      .base_url = server.url(),
      .api_key = dialect == ProviderDialect::anthropic ? "test-key" : "",
      .model = "test-model",
      .dialect = dialect,
  };
}

[[nodiscard]] ScriptedResponse answer(std::string body,
                                      std::string request_id = "scripted-request") {
  return ScriptedResponse{
      .headers = {{.name = "request-id", .value = std::move(request_id)}},
      .body_chunks = {std::move(body)},
  };
}

[[nodiscard]] std::vector<std::string> split_before(const std::string& body,
                                                    const std::string_view marker) {
  const auto at = body.find(marker);
  REQUIRE(at != std::string::npos);
  return {body.substr(0, at), body.substr(at)};
}

constexpr std::string_view tricky_text = "line1\nline2\ttab \"quoted\" back\\slash";
const auto pretty_arguments = std::string{"{\n"
                                          "  \"city\":\n"
                                          "    \"Bos\\tton \\\"MA\\\"\"\n"
                                          "}"};
constexpr std::string_view expected_city = "Bos\tton \"MA\"";

struct RoundTrip {
  std::string text{};
  std::string city{};
};

[[nodiscard]] RoundTrip round_trip(const ProviderDialect dialect, std::string tool_body,
                                   std::string text_body) {
  auto server = start_server();
  server.enqueue(answer(std::move(tool_body)));
  server.enqueue(answer(std::move(text_body)));
  auto agent = Agent::create(server_config(server, dialect));
  REQUIRE(agent);
  REQUIRE(agent->tools().add<^^lookup>());

  RoundTrip observed;
  g_observed_city = &observed.city;
  const auto reply = agent->run("Weather?");
  g_observed_city = nullptr;
  REQUIRE(reply);
  observed.text = reply->text;
  return observed;
}

[[nodiscard]] int connect_stalled_reader(const ScriptedServer& server) {
  const auto url = server.url();
  const auto port_text = std::string_view{url}.substr(url.rfind(':') + 1);
  std::uint16_t port = 0;
  REQUIRE(
      std::from_chars(port_text.data(), port_text.data() + port_text.size(), port).ec ==
      std::errc{});

  const auto client = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(client >= 0);
  constexpr int receive_buffer = 1024;
  REQUIRE(::setsockopt(client, SOL_SOCKET, SO_RCVBUF, &receive_buffer,
                       sizeof(receive_buffer)) == 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::connect(client, reinterpret_cast<const sockaddr*>(&address),
                    sizeof(address)) == 0);
  constexpr std::string_view request =
      "POST /v1/messages HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n";
  REQUIRE(::send(client, request.data(), request.size(), 0) ==
          static_cast<ssize_t>(request.size()));
  return client;
}

} // namespace

TEST_CASE("close_after_chunks cuts the response and fails the run without committing") {
  auto server = start_server();
  server.enqueue({
      .body_chunks = split_before(harnesscpp::testing::anthropic_text_stream("partial"),
                                  "event: message_delta"),
      .close_after_chunks = 1,
  });
  auto agent = Agent::create(server_config(server));
  REQUIRE(agent);

  std::string streamed;
  const auto reply =
      agent->run("Question", [&](const std::string_view d) { streamed += d; });
  CHECK(streamed == "partial");
  REQUIRE_FALSE(reply);
  CHECK(reply.error().category == ErrorCategory::network);
  CHECK(reply.error().retryable);
  CHECK(server.requests().size() == 1);
  CHECK(agent->messages().empty());
}

TEST_CASE("unscripted request returns 404 with sanitized provider_detail") {
  auto server = start_server();
  CHECK_FALSE(server.wait_for_request(1, 1ms));
  auto agent = Agent::create(server_config(server));
  REQUIRE(agent);

  const auto reply = agent->run("Question");
  REQUIRE_FALSE(reply);
  CHECK(reply.error().category == ErrorCategory::protocol);
  CHECK(reply.error().http_status == 404);
  CHECK(reply.error().provider_detail == "anthropic:unscripted_request");
  CHECK(server.requests().size() == 1);
}

TEST_CASE("scripted error bodies supply sanitized provider tokens for 429 and 401") {
  auto server = start_server();
  server.enqueue({
      .status = 429,
      .body_chunks = {harnesscpp::testing::openai_error_body(429,
                                                             "rate_limit_exceeded")},
  });
  server.enqueue({
      .status = 401,
      .body_chunks = {harnesscpp::testing::openai_error_body(401, "invalid_api_key")},
  });
  server.enqueue({
      .status = 401,
      .body_chunks = {harnesscpp::testing::anthropic_error_body(
          "authentication_error")},
  });

  auto openai =
      Agent::create(server_config(server, ProviderDialect::openai_compatible));
  REQUIRE(openai);
  const auto limited = openai->run("Question");
  REQUIRE_FALSE(limited);
  CHECK(limited.error().category == ErrorCategory::rate_limit);
  CHECK(limited.error().retryable);
  CHECK(limited.error().http_status == 429);
  CHECK(limited.error().provider_detail == "openai:rate_limit_exceeded");

  const auto unauth_openai = openai->run("Question");
  REQUIRE_FALSE(unauth_openai);
  CHECK(unauth_openai.error().category == ErrorCategory::authentication);
  CHECK_FALSE(unauth_openai.error().retryable);
  CHECK(unauth_openai.error().provider_detail == "openai:invalid_api_key");

  auto anthropic = Agent::create(server_config(server, ProviderDialect::anthropic));
  REQUIRE(anthropic);
  const auto unauth_anthropic = anthropic->run("Question");
  REQUIRE_FALSE(unauth_anthropic);
  CHECK(unauth_anthropic.error().category == ErrorCategory::authentication);
  CHECK(unauth_anthropic.error().provider_detail == "anthropic:authentication_error");
}

TEST_CASE("scripted Anthropic and OpenAI bodies round-trip text and arguments needing "
          "escaping") {
  const auto anthropic = round_trip(
      ProviderDialect::anthropic,
      harnesscpp::testing::anthropic_tool_stream(
          {{.id = R"(call_"a")", .name = "lookup", .arguments = pretty_arguments}},
          R"(msg_"tools")"),
      harnesscpp::testing::anthropic_text_stream(tricky_text, R"(msg_"text")",
                                                 R"(req_"id")"));
  CHECK(anthropic.text == tricky_text);
  CHECK(anthropic.city == expected_city);

  const auto openai = round_trip(
      ProviderDialect::openai_compatible,
      harnesscpp::testing::openai_tool_stream(
          {{.id = R"(call_"a")", .name = "lookup", .arguments = pretty_arguments}},
          R"(chatcmpl_"tools")"),
      harnesscpp::testing::openai_text_stream(tricky_text, R"(chatcmpl_"text")"));
  CHECK(openai.text == tricky_text);
  CHECK(openai.city == expected_city);
}

TEST_CASE("destroying the server does not wait on a client that stopped reading") {
  auto server = start_server();
  constexpr std::size_t body_size = std::size_t{32} * 1024 * 1024;
  server.enqueue({.body_chunks = {std::string(body_size, 'x')}});
  const auto client = connect_stalled_reader(server);
  REQUIRE(server.wait_for_request(1));

  std::promise<void> destroyed;
  auto done = destroyed.get_future();
  std::thread destroyer{
      [stopping = std::move(server), destroyed = std::move(destroyed)]() mutable {
        {
          const auto last = std::move(stopping);
        }
        destroyed.set_value();
      }};
  const auto finished = done.wait_for(5s) == std::future_status::ready;
  ::close(client);
  destroyer.join();
  CHECK(finished);
}

TEST_CASE("raw_response sends verbatim wire bytes and honors hold") {
  auto server = start_server();
  const auto stream = harnesscpp::testing::anthropic_text_stream("raw answer");
  server.enqueue({
      .hold = true,
      .raw_response = "HTTP/1.1 200 Raw\r\n"
                      "Content-Type: text/event-stream\r\n"
                      "request-id: raw-req\r\n"
                      "Connection: close\r\n"
                      "Content-Length: " +
                      std::to_string(stream.size()) + "\r\n\r\n" + stream,
  });
  auto agent = Agent::create(server_config(server));
  REQUIRE(agent);

  auto future =
      std::async(std::launch::async, [&agent] { return agent->run("Raw question"); });
  REQUIRE(server.wait_for_request(1));
  CHECK(future.wait_for(20ms) == std::future_status::timeout);

  server.release();
  const auto reply = future.get();
  REQUIRE(reply);
  CHECK(reply->text == "raw answer");
  CHECK(reply->provider_request_id == "raw-req");
}

TEST_CASE("match routes responses and releases to the matching request body") {
  auto server = start_server();
  auto beta = answer(harnesscpp::testing::anthropic_text_stream("for beta"));
  beta.match = "beta";
  beta.hold = true;
  auto any = answer(harnesscpp::testing::anthropic_text_stream("for anyone"));
  any.hold = true;
  server.enqueue(beta);
  server.enqueue(any);
  server.release("beta");

  auto first = Agent::create(server_config(server));
  auto second = Agent::create(server_config(server));
  REQUIRE(first);
  REQUIRE(second);

  auto alpha_future =
      std::async(std::launch::async, [&first] { return first->run("alpha"); });
  REQUIRE(server.wait_for_request(1));
  CHECK(server.remaining() == 1);

  const auto beta_reply = second->run("beta");
  REQUIRE(beta_reply);
  CHECK(beta_reply->text == "for beta");
  CHECK(alpha_future.wait_for(20ms) == std::future_status::timeout);

  server.release("alpha");
  const auto alpha_reply = alpha_future.get();
  REQUIRE(alpha_reply);
  CHECK(alpha_reply->text == "for anyone");
}
