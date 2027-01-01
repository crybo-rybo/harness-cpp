#include "kernel/transport/curl_transport.hpp"
#include "kernel/transport/transport.hpp"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <harnesscpp/error.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using harnesscpp::ErrorCategory;
using harnesscpp::detail::BodyChunkSink;
using harnesscpp::detail::CurlTransport;
using harnesscpp::detail::FinishedTransfer;
using harnesscpp::detail::TransportRequest;
using harnesscpp::detail::TransportResult;
using harnesscpp::testing::ScriptedResponse;
using harnesscpp::testing::ScriptedServer;

// A scripted server with one response.
[[nodiscard]] ScriptedServer serve(ScriptedResponse response) {
  auto server = ScriptedServer::create();
  REQUIRE(server);
  server->enqueue(std::move(response));
  return std::move(*server);
}

// The only request that `server` received.
[[nodiscard]] harnesscpp::testing::CapturedRequest
only_request(const ScriptedServer& server) {
  const auto requests = server.requests();
  REQUIRE(requests.size() == 1);
  return requests.front();
}

[[nodiscard]] bool has_header(const harnesscpp::testing::CapturedRequest& request,
                              const std::string_view name,
                              const std::string_view value) {
  return std::ranges::any_of(request.headers, [name, value](const auto& header) {
    return header.name == name && header.value == value;
  });
}

// Records the request and then sends nothing, so the transfer stays in flight.
[[nodiscard]] ScriptedServer held_server() {
  return serve({.body_chunks = {"body"}, .hold = true});
}

[[nodiscard]] TransportRequest request(const std::string& url) {
  return TransportRequest{
      .url = url,
      .headers =
          {
              {"Content-Type", "application/json"},
              {"x-api-key", "test-key-never-log"},
          },
      .body = R"({"prompt":"request-body-never-log"})",
      .provider_namespace = "anthropic",
  };
}

[[nodiscard]] BodyChunkSink append_to(std::string& body) {
  return BodyChunkSink{[&body](const std::string_view chunk) -> harnesscpp::Status {
    body.append(chunk);
    return {};
  }};
}

constexpr auto no_deadline = std::chrono::steady_clock::time_point::max();
constexpr harnesscpp::TurnId first_turn{1};
constexpr harnesscpp::TurnId second_turn{2};

// Drives the transport until a transfer ends by itself.
[[nodiscard]] FinishedTransfer next_finished(CurlTransport& transport) {
  while (true) {
    auto finished = transport.poll(no_deadline);
    if (!finished.empty()) {
      REQUIRE(finished.size() == 1);
      return std::move(finished.front());
    }
  }
}

// One transfer from start to end on `transport`.
[[nodiscard]] harnesscpp::Result<TransportResult>
perform_on(CurlTransport& transport, const TransportRequest& request,
           const BodyChunkSink& sink) {
  if (auto started = transport.start(first_turn, request, sink); !started) {
    return std::unexpected(std::move(started.error()));
  }
  return next_finished(transport).result;
}

[[nodiscard]] harnesscpp::Result<TransportResult>
perform_with(const TransportRequest& request, const BodyChunkSink& sink) {
  CurlTransport transport;
  return perform_on(transport, request, sink);
}

struct Outcome {
  harnesscpp::Result<TransportResult> result;
  std::string body;
};

// perform_with, collecting whatever reaches the sink.
[[nodiscard]] Outcome perform_once(const TransportRequest& request) {
  Outcome outcome;
  outcome.result = perform_with(request, append_to(outcome.body));
  return outcome;
}

// Replaces the loopback IP literal in a scripted server URL with a hostname so
// CurlTransport exercises host resolution and CURLOPT_RESOLVE.
[[nodiscard]] std::string hostname_url(const ScriptedServer& server,
                                       const std::string_view host) {
  auto url = server.url();
  const auto pos = url.find("127.0.0.1");
  REQUIRE(pos != std::string::npos);
  url.replace(pos, std::string_view{"127.0.0.1"}.size(), host);
  return url;
}

// Deterministic fake host lookup that blocks until released and tracks how many
// concurrent lookups ran. Its destructor unblocks and drains every active call.
struct StalledLookup {
  std::mutex mutex{};
  std::condition_variable cv{};
  bool released{false};
  std::size_t started{0};
  std::size_t active{0};
  std::size_t peak_active{0};
  std::vector<std::string> addresses{"127.0.0.1"};

  ~StalledLookup() { release_and_drain(); }

  std::vector<std::string> operator()(const std::string_view) {
    std::unique_lock lock{mutex};
    ++started;
    ++active;
    peak_active = std::max(peak_active, active);
    cv.notify_all();
    cv.wait(lock, [this] { return released; });
    --active;
    const auto result = addresses;
    cv.notify_all();
    return result;
  }

  void wait_for_started(const std::size_t count) {
    std::unique_lock lock{mutex};
    cv.wait(lock, [this, count] { return started >= count; });
  }

  void release_and_drain() {
    std::unique_lock lock{mutex};
    released = true;
    cv.notify_all();
    cv.wait(lock, [this] { return active == 0; });
  }

  [[nodiscard]] std::size_t started_count() {
    const std::scoped_lock lock{mutex};
    return started;
  }

  [[nodiscard]] std::size_t peak_active_count() {
    const std::scoped_lock lock{mutex};
    return peak_active;
  }
};

} // namespace

TEST_CASE("curl runtime rejects capabilities that cannot honor host shutdown") {
  using harnesscpp::detail::CurlRuntimeCapabilities;
  using harnesscpp::detail::validate_curl_runtime_capabilities;

  REQUIRE(validate_curl_runtime_capabilities({
      .version_number = CURL_VERSION_BITS(7, 84, 0),
      .thread_safe = true,
      .asynchronous_dns = true,
  }));

  const auto old_version = validate_curl_runtime_capabilities({
      .version_number = CURL_VERSION_BITS(7, 83, 0),
      .thread_safe = true,
      .asynchronous_dns = true,
  });
  REQUIRE_FALSE(old_version);
  CHECK(old_version.error().category == ErrorCategory::invalid_config);

  const auto unsafe_global = validate_curl_runtime_capabilities({
      .version_number = CURL_VERSION_BITS(7, 84, 0),
      .thread_safe = false,
      .asynchronous_dns = true,
  });
  REQUIRE_FALSE(unsafe_global);
  CHECK(unsafe_global.error().category == ErrorCategory::invalid_config);

  const auto blocking_resolver = validate_curl_runtime_capabilities({
      .version_number = CURL_VERSION_BITS(7, 84, 0),
      .thread_safe = true,
      .asynchronous_dns = false,
  });
  REQUIRE_FALSE(blocking_resolver);
  CHECK(blocking_resolver.error().category == ErrorCategory::invalid_config);
}

TEST_CASE("curl transport posts request data and returns response metadata") {
  const auto server = serve({
      .headers = {{.name = "Content-Type", .value = "application/json"},
                  {.name = "request-id", .value = "req-123"}},
      .body_chunks = {R"({"text":"hello"})"},
  });

  const auto [result, body] = perform_once(request(server.url() + "/v1/messages"));

  REQUIRE(result);
  CHECK(result->status_code == 200);
  CHECK(result->provider_request_id == "req-123");
  CHECK(body == R"({"text":"hello"})");
  const auto posted = only_request(server);
  CHECK(posted.method == "POST");
  CHECK(posted.target == "/v1/messages");
  CHECK(has_header(posted, "Content-Type", "application/json"));
  CHECK(posted.body == R"({"prompt":"request-body-never-log"})");
}

TEST_CASE("curl transport sends extra headers and routes through a configured proxy") {
  // The scripted server stands in for the proxy: curl sends an absolute-form
  // request line to it rather than resolving the unreachable origin host. The
  // server speaks plain HTTP only, so the CA bundle option is covered by
  // configuration validation and the provider request carry-through tests.
  const auto server = serve({
      .headers = {{.name = "Content-Type", .value = "application/json"}},
      .body_chunks = {R"({"text":"via"})"},
  });
  auto proxied = request("http://example.invalid/v1/messages");
  proxied.proxy = server.url();
  proxied.headers.push_back({"x-harnesscpp-example", "1"});

  const auto [result, body] = perform_once(proxied);

  REQUIRE(result);
  CHECK(result->status_code == 200);
  CHECK(body == R"({"text":"via"})");
  const auto posted = only_request(server);
  CHECK(posted.method == "POST");
  CHECK(posted.target == "http://example.invalid/v1/messages");
  CHECK(has_header(posted, "x-harnesscpp-example", "1"));
}

// The scripted server synthesizes chunked responses by default, so a declared
// length needs raw_response.
TEST_CASE("curl transport enforces declared response size before the sink") {
  const auto server = serve({
      .raw_response = "HTTP/1.1 200 OK\r\nContent-Length: 18\r\n"
                      "Connection: close\r\n\r\nresponse-too-large",
  });
  auto bounded_request = request(server.url());
  bounded_request.limits.max_response_bytes = 4;
  std::size_t sink_calls{};
  BodyChunkSink sink{[&sink_calls](std::string_view) -> harnesscpp::Status {
    ++sink_calls;
    return {};
  }};

  const auto result = perform_with(bounded_request, sink);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::resource_limit);
  CHECK(sink_calls == 0);
}

TEST_CASE("curl transport enforces streamed response size before each sink call") {
  const auto server = serve({.body_chunks = {"large"}});
  auto bounded_request = request(server.url());
  bounded_request.limits.max_response_bytes = 4;

  const auto [result, body] = perform_once(bounded_request);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::resource_limit);
  CHECK(body.size() <= bounded_request.limits.max_response_bytes);
}

TEST_CASE("curl transport propagates and sanitizes response consumer errors") {
  const auto server = serve({
      .headers = {{.name = "request-id", .value = "header-request"}},
      .body_chunks = {"body"},
  });

  SECTION("sanitizes unsafe detail and preserves non-empty message") {
    BodyChunkSink sink{[](std::string_view) -> harnesscpp::Status {
      return std::unexpected(harnesscpp::Error{
          .category = ErrorCategory::resource_limit,
          .retryable = true,
          .message = "SSE event exceeds the configured byte limit",
          .provider_detail = "api-key-never-log",
      });
    }};

    const auto result = perform_with(request(server.url()), sink);

    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::resource_limit);
    CHECK(result.error().retryable);
    CHECK(result.error().message == "SSE event exceeds the configured byte limit");
    CHECK(result.error().provider_detail.empty());
  }

  SECTION("falls back when consumer error message is empty") {
    BodyChunkSink sink{[](std::string_view) -> harnesscpp::Status {
      return std::unexpected(harnesscpp::Error{
          .category = ErrorCategory::resource_limit,
          .retryable = true,
          .message = "",
          .provider_detail = "api-key-never-log",
      });
    }};

    const auto result = perform_with(request(server.url()), sink);

    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::resource_limit);
    CHECK(result.error().retryable);
    CHECK(result.error().message == "response consumer rejected response data");
    CHECK(result.error().provider_detail.empty());
  }

  SECTION("preserves safe detail, body request id, and 200 status") {
    BodyChunkSink sink{[](std::string_view) -> harnesscpp::Status {
      return std::unexpected(harnesscpp::Error{
          .category = ErrorCategory::network,
          .retryable = true,
          .message = "Anthropic stream returned an error",
          .provider_detail = "anthropic:overloaded_error",
          .provider_request_id = "body-request",
      });
    }};

    const auto result = perform_with(request(server.url()), sink);

    REQUIRE_FALSE(result);
    CHECK(result.error().message == "Anthropic stream returned an error");
    CHECK(result.error().provider_detail == "anthropic:overloaded_error");
    CHECK(result.error().provider_request_id == "body-request");
    // An in-stream provider failure carries the 200 status it arrived on.
    CHECK(result.error().http_status == 200);
  }

  SECTION("falls back to response request id when consumer error omits it") {
    BodyChunkSink sink{[](std::string_view) -> harnesscpp::Status {
      return std::unexpected(harnesscpp::Error{
          .category = ErrorCategory::network,
          .retryable = true,
          .attempt = 4,
          .message = "private message",
          .provider_detail = "provider:safe_code",
          .retry_after = std::chrono::milliseconds{31},
          .turn_id = harnesscpp::TurnId{9},
      });
    }};

    const auto result = perform_with(request(server.url()), sink);

    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::network);
    CHECK(result.error().provider_detail == "provider:safe_code");
    CHECK(result.error().retryable);
    CHECK(result.error().retry_after == std::chrono::milliseconds{31});
    CHECK(result.error().turn_id == harnesscpp::TurnId{9});
    CHECK(result.error().attempt == 4);
    CHECK(result.error().provider_request_id == "header-request");
  }
}

// The scripted server frames synthesized bodies itself, so malformed framing
// needs raw_response.
TEST_CASE("curl transport rejects malformed response framing") {
  const auto server = serve({
      .raw_response = "HTTP/1.1 200 OK\r\nContent-Length: not-a-size\r\n"
                      "Connection: close\r\n\r\nbody",
  });

  const auto [result, body] = perform_once(request(server.url()));

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
  CHECK(body.empty());
}

TEST_CASE("curl transport confines an echoed request to the provider message") {
  struct Case {
    int status;
    ErrorCategory category;
    bool retryable;
    std::string_view response_body;
    std::string_view provider_detail;
  };
  constexpr std::string_view plain_body = "test-key-never-log request-body-never-log";
  constexpr std::string_view error_body =
      R"({"type":"error","error":{"type":"not_found_error",)"
      R"("message":"test-key-never-log request-body-never-log"}})";
  constexpr std::array cases{
      Case{401, ErrorCategory::authentication, false, plain_body, ""},
      Case{429, ErrorCategory::rate_limit, true, plain_body, ""},
      Case{503, ErrorCategory::network, true, plain_body, ""},
      Case{400, ErrorCategory::protocol, false, plain_body, ""},
      Case{404, ErrorCategory::protocol, false, error_body,
           "anthropic:not_found_error"},
  };

  for (const auto& test_case : cases) {
    CAPTURE(test_case.status);
    const auto rate_limited = test_case.category == ErrorCategory::rate_limit;
    std::vector<harnesscpp::HttpHeader> headers{
        {.name = "request-id", .value = "failed-request"}};
    if (rate_limited) {
      headers.push_back({.name = "Retry-After", .value = "7"});
    }
    const auto server = serve({
        .status = test_case.status,
        .headers = std::move(headers),
        .body_chunks = {std::string{test_case.response_body}},
    });

    const auto [result, body] = perform_once(request(server.url()));

    REQUIRE_FALSE(result);
    CHECK(result.error().category == test_case.category);
    CHECK(result.error().retryable == test_case.retryable);
    CHECK(result.error().http_status == test_case.status);
    CHECK(result.error().provider_request_id == "failed-request");
    if (rate_limited) {
      CHECK(result.error().retry_after == std::chrono::seconds{7});
    } else {
      CHECK_FALSE(result.error().retry_after);
    }
    CHECK(body.empty());
    // The transport does not know the API key. The worker redacts it from the
    // provider's words before the error leaves the library.
    CHECK(result.error().provider_message == plain_body);
    CHECK(result.error().message.find("test-key-never-log") == std::string::npos);
    CHECK(result.error().message.find("request-body-never-log") == std::string::npos);
    CHECK(result.error().provider_detail == test_case.provider_detail);
  }
}

TEST_CASE("curl transport fails a silent response after the idle bound") {
  using namespace std::chrono_literals;
  const auto server = held_server();
  auto silent_request = request(server.url());
  silent_request.timeouts.connect = 1s;
  silent_request.timeouts.idle = 1s;
  silent_request.timeouts.transfer = std::nullopt;

  const auto started = std::chrono::steady_clock::now();
  const auto result = perform_once(silent_request).result;
  const auto elapsed = std::chrono::steady_clock::now() - started;

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::network);
  CHECK(result.error().retryable);
  CHECK(result.error().message == "transfer timed out");
  CHECK(result.error().http_status == 0);
  // The bound fires, but not at exactly `idle`: libcurl compares a rolling
  // average speed, and the request body just uploaded keeps that average above
  // the limit until the averaging window rolls past it. Measured on curl 8.7.1
  // (and reproducible with the stock curl CLI on a POST): failure lands at
  // roughly idle + 6 s, against idle + 0.05 s for a GET. The guarantee under
  // test is that a permanently silent response fails instead of hanging. The
  // bound stays below this suite's ctest TIMEOUT of 15 s, so a slow failure
  // reports here instead of as a timeout.
  CHECK(elapsed < 12s);
}

TEST_CASE("curl transport fails a held response after the total transfer bound") {
  using namespace std::chrono_literals;
  const auto server = held_server();
  auto bounded_request = request(server.url());
  bounded_request.timeouts.connect = 1s;
  // The idle bound is far away, so only the total transfer bound can end this.
  bounded_request.timeouts.idle = 30s;
  bounded_request.timeouts.transfer = 1s;

  const auto started = std::chrono::steady_clock::now();
  const auto result = perform_once(bounded_request).result;
  const auto elapsed = std::chrono::steady_clock::now() - started;

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::network);
  CHECK(result.error().retryable);
  CHECK(result.error().message == "transfer timed out");
  CHECK(result.error().http_status == 0);
  // The guarantee under test is that a permanently held response ends instead of
  // hanging; the bound is generous so a loaded sanitizer runner cannot flake it.
  CHECK(elapsed < 10s);
}

TEST_CASE("a cancelled transfer ends unreported while another one completes") {
  auto server = ScriptedServer::create();
  REQUIRE(server);
  server->enqueue({.match = "one", .body_chunks = {"one"}, .hold = true});
  server->enqueue({.match = "two", .body_chunks = {"two"}, .hold = true});
  CurlTransport transport;
  std::string first_body;
  std::string second_body;
  auto first_request = request(server->url());
  first_request.body = "one";
  auto second_request = request(server->url());
  second_request.body = "two";
  REQUIRE(transport.start(first_turn, std::move(first_request), append_to(first_body)));
  REQUIRE(
      transport.start(second_turn, std::move(second_request), append_to(second_body)));
  CHECK(transport.in_flight() == 2);
  while (server->requests().size() < 2) {
    REQUIRE(
        transport.poll(std::chrono::steady_clock::now() + std::chrono::milliseconds{10})
            .empty());
  }

  transport.cancel(first_turn);
  CHECK(transport.in_flight() == 1);
  server->release("two");
  const auto finished = next_finished(transport);

  CHECK(finished.turn_id == second_turn);
  CHECK(finished.result);
  CHECK(transport.in_flight() == 0);
  CHECK(first_body.empty());
  CHECK(second_body == "two");
}

TEST_CASE("a wake that comes before the wait still ends it") {
  CurlTransport transport;
  transport.wake();
  // Without the wake this waits for libcurl's longest poll, past the suite's timeout.
  CHECK(transport.poll(no_deadline).empty());
}

TEST_CASE("curl transport never forwards redirect bodies to the response sink") {
  const auto server = serve({
      .status = 302,
      .headers = {{.name = "Location", .value = "/elsewhere"}},
      .body_chunks = {"event: content_block_delta\r\ndata: semantic-output\r\n\r\n"},
  });

  const auto [result, body] = perform_once(request(server.url()));

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
  CHECK(body.empty());
}

TEST_CASE("curl transport parses HTTP-date Retry-After values") {
  const auto server = serve({
      .status = 429,
      .headers = {{.name = "Retry-After", .value = "Wed, 21 Oct 2099 07:28:00 GMT"}},
      .body_chunks = {"retry later"},
  });

  const auto [result, body] = perform_once(request(server.url()));

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::rate_limit);
  REQUIRE(result.error().retry_after);
  CHECK(*result.error().retry_after > std::chrono::hours{24});
  CHECK(body.empty());
}

TEST_CASE("curl callbacks contain response consumer exceptions") {
  const auto server = serve({.body_chunks = {"body"}});
  BodyChunkSink sink{[](std::string_view) -> harnesscpp::Status { throw 42; }};

  const auto result = perform_with(request(server.url()), sink);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
  CHECK(result.error().message == "response body processing failed");
}

TEST_CASE("curl transport validates request and headers before network IO") {
  auto invalid_request = request("http://127.0.0.1:1/");
  invalid_request.headers.push_back({"x-bad", "value\r\ninjected: true"});
  auto result = perform_once(invalid_request).result;
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  result = perform_once(request("")).result;
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_config);

  result = perform_with(request("http://127.0.0.1:1/"), BodyChunkSink{});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_state);
}

TEST_CASE("consecutive transfers reuse one connection") {
  constexpr std::string_view body = R"({"text":"hello"})";
  const std::string keep_alive =
      "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
      std::string{body};
  auto server = ScriptedServer::create();
  REQUIRE(server);
  server->enqueue({.raw_response = keep_alive, .keep_alive = true});
  server->enqueue({.raw_response = keep_alive, .keep_alive = false});
  CurlTransport transport;

  for (int attempt = 0; attempt < 2; ++attempt) {
    INFO("attempt " << attempt);
    std::string received;
    const auto result = perform_on(transport, request(server->url() + "/v1/messages"),
                                   append_to(received));
    REQUIRE(result);
    CHECK(result->status_code == 200);
    CHECK(received == body);
  }

  // Rebuilding the multi handle per attempt would discard libcurl's connection
  // cache and force a second TCP connect, and with TLS a second handshake.
  CHECK(server->accepted_connections() == 1);
}

// Synthesized responses send no interim status line, so 100 Continue needs
// raw_response.
TEST_CASE("curl transport discards interim metadata and honors disabled TLS checks") {
  const auto server = serve({
      .raw_response = "HTTP/1.1 100 Continue\r\n"
                      "request-id: interim-request\r\n\r\n"
                      "HTTP/1.1 200 OK\r\n"
                      "request-id: final-request\r\n"
                      "Content-Length: 2\r\nConnection: close\r\n\r\nok",
  });
  auto local_request = request(server.url());
  local_request.tls_verify_peer = false;
  local_request.timeouts.connect = std::chrono::milliseconds::max();
  local_request.timeouts.transfer = std::chrono::milliseconds::max();

  const auto [result, body] = perform_once(local_request);

  REQUIRE(result);
  CHECK(result->status_code == 200);
  // The final status line resets the metadata the interim response recorded, so
  // the interim request id never reaches the caller.
  CHECK(result->provider_request_id == "final-request");
  CHECK(body == "ok");
}

TEST_CASE("curl transport classifies malformed and unsupported URLs locally") {
  constexpr std::array urls{
      std::string_view{"://malformed"},
      std::string_view{"unsupported-harnesscpp-scheme://localhost/"},
  };

  for (const auto url : urls) {
    CAPTURE(std::string{url});

    const auto [result, body] = perform_once(request(std::string{url}));

    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::protocol);
    CHECK(result.error().message == "invalid server response");
    CHECK_FALSE(result.error().retryable);
    CHECK(body.empty());
  }
}

TEST_CASE("curl transport recognizes all request-id spellings in arrival order") {
  const std::string max_identifier(256, 'r');
  const auto anthropic_wins = serve({
      .headers = {{.name = "request-id", .value = "req-first"},
                  {.name = "X-ReQuEsT-Id", .value = "req-second"},
                  {.name = "Anthropic-Request-Id", .value = max_identifier},
                  {.name = "trace-id", .value = "ignored-trace"}},
      .body_chunks = {"ok"},
  });
  const auto [first_result, first_body] = perform_once(request(anthropic_wins.url()));
  REQUIRE(first_result);
  CHECK(first_result->provider_request_id == max_identifier);
  CHECK(first_body == "ok");

  const auto x_request_wins = serve({
      .headers = {{.name = "anthropic-request-id", .value = "req-anthropic"},
                  {.name = "X-Request-Id", .value = "req-x"}},
      .body_chunks = {"ok"},
  });
  const auto [second_result, second_body] = perform_once(request(x_request_wins.url()));
  REQUIRE(second_result);
  CHECK(second_result->provider_request_id == "req-x");
  CHECK(second_body == "ok");
}

TEST_CASE("curl transport rejects oversized request-id before delivering body") {
  const std::string oversized(257, 'x');
  const auto server = serve({
      .headers = {{.name = "anthropic-request-id", .value = oversized}},
      .body_chunks = {"must-not-reach-sink"},
  });
  std::size_t sink_calls{};
  BodyChunkSink sink{[&sink_calls](std::string_view) -> harnesscpp::Status {
    ++sink_calls;
    return {};
  }};

  const auto result = perform_with(request(server.url()), sink);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
  CHECK(sink_calls == 0);

  const auto empty_body_server = serve({
      .status = 204,
      .headers = {{.name = "Request-Id", .value = oversized}},
  });
  const auto empty_result = perform_with(request(empty_body_server.url()), sink);

  REQUIRE_FALSE(empty_result);
  CHECK(empty_result.error().category == ErrorCategory::protocol);
  CHECK(empty_result.error().http_status == 204);
  CHECK(sink_calls == 0);
}

TEST_CASE("curl transport counts headers and body against max_response_bytes") {
  constexpr std::string_view headers = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\n";
  constexpr std::string_view body_payload = "123456";
  const auto server = serve({
      .raw_response = std::string{headers} + std::string{body_payload},
  });
  auto bounded_request = request(server.url());
  // Headers fit within the budget, and the body is smaller than the limit on
  // its own, so only header + body exceeds max_response_bytes.
  bounded_request.limits.max_response_bytes = headers.size() + 3;

  const auto [result, body] = perform_once(bounded_request);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::resource_limit);
  CHECK(body.size() <= 3);
}

TEST_CASE("curl transport uses the first valid Retry-After from the final response") {
  using namespace std::chrono_literals;
  using Millis = std::chrono::milliseconds;
  constexpr auto max_seconds =
      std::min<std::uintmax_t>(std::numeric_limits<std::size_t>::max(),
                               std::numeric_limits<Millis::rep>::max() / 1000);
  struct Case {
    std::string headers;
    std::optional<Millis> delay;
  };
  const Case cases[]{
      {"", std::nullopt},
      {"Retry-After: still-not-a-date\r\n", std::nullopt},
      {"Retry-After: 12bad\r\n", std::nullopt},
      {"Retry-After: 0\r\n", 0ms},
      {"Retry-After: Thu, 01 Jan 1970 00:00:00 GMT\r\n", 0ms},
      {"Retry-After: 86400\r\n", 24h},
      {"Retry-After: invalid\r\nRetry-After: 7\r\n", 7s},
      {"Retry-After: 7\r\nRetry-After: invalid\r\n", 7s},
      {"Retry-After: 7\r\nRetry-After: 1\r\n", 7s},
      {"Retry-After: " + std::to_string(std::numeric_limits<std::size_t>::max()) +
           "\r\n",
       Millis{static_cast<Millis::rep>(max_seconds) * 1000}},
  };
  for (const auto& test : cases) {
    CAPTURE(test.headers);
    const auto server = serve({
        .raw_response =
            "HTTP/1.1 503 Unavailable\r\n" + test.headers + "Content-Length: 0\r\n\r\n",
    });
    const auto [result, body] = perform_once(request(server.url()));
    REQUIRE_FALSE(result);
    CHECK(result.error().http_status == 503);
    CHECK(result.error().retry_after == test.delay);
    CHECK(body.empty());
  }
}

TEST_CASE("curl transport applies request-id and retry metadata from trailers") {
  const auto server = serve({
      .raw_response = "HTTP/1.1 429 Wait\r\nTransfer-Encoding: chunked\r\n"
                      "Trailer: Request-Id, Retry-After\r\n\r\n"
                      "1\r\nx\r\n0\r\nRequest-Id: trace-42\r\nRetry-After: 7\r\n\r\n",
  });
  const auto [result, body] = perform_once(request(server.url()));
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::rate_limit);
  CHECK(result.error().provider_request_id == "trace-42");
  CHECK(result.error().retry_after == std::chrono::seconds{7});
  CHECK(body.empty());
}

TEST_CASE("curl transport rejects malformed fields and oversized trailer ids") {
  const std::string responses[]{
      "HTTP/1.1 200 OK\r\n:foo\r\nContent-Length: 1\r\n\r\nx",
      "HTTP/1.1 200 OK\r\nnot-a-header\r\nContent-Length: 1\r\n\r\nx",
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: Request-Id\r\n\r\n"
      "1\r\nx\r\n0\r\nRequest-Id: " +
          std::string(257, 't') + "\r\n\r\n",
  };
  for (const auto& response : responses) {
    CAPTURE(response);
    const auto server = serve({.raw_response = response});
    const auto outcome = perform_once(request(server.url()));
    REQUIRE_FALSE(outcome.result);
    CHECK(outcome.result.error().category == ErrorCategory::protocol);
    CHECK_FALSE(outcome.result.error().retryable);
  }
}

TEST_CASE("sequential hostname transfers reuse DNS without occupying a resolver slot") {
  auto server = ScriptedServer::create();
  REQUIRE(server);
  StalledLookup lookup;
  lookup.release_and_drain();
  CurlTransport transport{
      [&lookup](const std::string_view host) { return lookup(host); }, 1};

  // Close each connection so the next one needs a resolved address.
  for (const auto host : {"one.example", "one.example", "two.example", "one.example"}) {
    CAPTURE(host);
    server->enqueue({.body_chunks = {"ok"}});
    std::string body;
    const auto req = request(hostname_url(*server, host));
    REQUIRE(perform_on(transport, req, append_to(body)));
    CHECK(body == "ok");
  }
  CHECK(lookup.started_count() == 2);
}

TEST_CASE("DNS eviction drops the oldest answer and preserves a pending lookup") {
  auto server = ScriptedServer::create();
  REQUIRE(server);
  StalledLookup stalled;
  StalledLookup ready;
  ready.release_and_drain();
  CurlTransport transport{[&](std::string_view host) {
                            return host == "pending.example" ? stalled(host)
                                                             : ready(host);
                          },
                          2};
  std::string body;
  const auto slow = request(hostname_url(*server, "pending.example"));
  REQUIRE(transport.start(first_turn, slow, append_to(body)));
  stalled.wait_for_started(1);
  transport.cancel(first_turn);

  const auto fetch = [&](const TransportRequest& req) {
    server->enqueue({.body_chunks = {"ok"}});
    REQUIRE(perform_on(transport, req, append_to(body)));
  };
  // The resolver retains 64 completed answers in addition to active lookups.
  for (int i = 0; i < 65; ++i) {
    fetch(request(hostname_url(*server, "host-" + std::to_string(i) + ".example")));
  }
  fetch(request(hostname_url(*server, "host-64.example")));
  CHECK(ready.started_count() == 65);
  fetch(request(hostname_url(*server, "host-0.example")));
  CHECK(ready.started_count() == 66);
  stalled.release_and_drain();
  fetch(slow);
  CHECK(stalled.started_count() == 1);
}

TEST_CASE("a failed lookup does not poison the DNS cache") {
  const auto server = serve({.body_chunks = {"ok"}});
  const auto req = request(hostname_url(server, "retry.example"));
  CurlTransport transport{[attempt = 0](std::string_view) mutable {
    if (++attempt == 1) {
      return std::vector<std::string>{};
    }
    return std::vector<std::string>{"127.0.0.1"};
  }};
  std::string body;
  REQUIRE_FALSE(perform_on(transport, req, append_to(body)));
  REQUIRE(perform_on(transport, req, append_to(body)));
  CHECK(body == "ok");
}

TEST_CASE("DNS and the HTTP response share one transfer timeout") {
  using namespace std::chrono_literals;
  auto server = held_server();
  auto req = request(hostname_url(server, "slow.example"));
  req.timeouts.transfer = 750ms;
  CurlTransport transport{[](std::string_view) {
    std::this_thread::sleep_for(500ms);
    return std::vector<std::string>{"127.0.0.1"};
  }};
  // Each phase fits in the budget on its own. A fresh timeout after DNS
  // would allow this response through.
  std::jthread release{[&server] {
    if (server.wait_for_request(1, 2s)) {
      std::this_thread::sleep_for(500ms);
      server.release();
    }
  }};
  std::string body;
  const auto result = perform_on(transport, req, append_to(body));
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::network);
  CHECK(result.error().retryable);
  CHECK(result.error().message == "transfer timed out");
  CHECK(body.empty());
}

TEST_CASE("a ready DNS result cannot revive an expired connection attempt") {
  using namespace std::chrono_literals;
  const auto server = serve({.body_chunks = {"late"}});
  auto req = request(hostname_url(server, "late.example"));
  req.timeouts.connect = 30ms;
  StalledLookup lookup;
  CurlTransport transport{
      [&lookup](const std::string_view host) { return lookup(host); }};
  std::string body;
  REQUIRE(transport.start(first_turn, req, append_to(body)));
  lookup.wait_for_started(1);
  lookup.release_and_drain();
  std::this_thread::sleep_for(50ms);
  const auto finished = next_finished(transport);
  REQUIRE_FALSE(finished.result);
  CHECK(finished.result.error().message == "transfer timed out");
  CHECK(server.requests().empty());
}

TEST_CASE("repeated cancellations against a stalled host share one DNS lookup") {
  using namespace std::chrono_literals;
  const auto server = serve({.body_chunks = {R"({"text":"resolved"})"}});
  const auto url = hostname_url(server, "slow.example") + "/v1/messages";

  StalledLookup lookup;
  CurlTransport transport{
      [&lookup](const std::string_view host) { return lookup(host); }, 2};

  // Eight consecutive cancellations against the same stalled host must share the
  // single in-flight lookup rather than spawning eight detached resolver threads.
  for (std::size_t round = 0; round < 8; ++round) {
    CAPTURE(round);
    std::string body;
    REQUIRE(transport.start(first_turn, request(url), append_to(body)));
    CHECK(transport.in_flight() == 1);
    lookup.wait_for_started(1);
    const auto started = std::chrono::steady_clock::now();
    transport.cancel(first_turn);
    CHECK(std::chrono::steady_clock::now() - started < 500ms);
    CHECK(transport.in_flight() == 0);
  }
  CHECK(lookup.started_count() == 1);
  CHECK(lookup.peak_active_count() == 1);

  // An uncancelled request while the lookup is still stalled hits the connect
  // timeout without starting a second lookup.
  auto short_req = request(url);
  short_req.timeouts.connect = 30ms;
  {
    std::string body;
    const auto timed_out = perform_on(transport, short_req, append_to(body));
    REQUIRE_FALSE(timed_out);
    CHECK(timed_out.error().category == ErrorCategory::network);
    CHECK(timed_out.error().retryable);
    CHECK(timed_out.error().message == "transfer timed out");
  }
  CHECK(lookup.started_count() == 1);

  CHECK(server.requests().empty());

  // Once the stalled lookup finishes, a subsequent request resolves cleanly and
  // connects through CURLOPT_RESOLVE.
  lookup.release_and_drain();
  std::string body;
  const auto completed = perform_on(transport, request(url), append_to(body));

  REQUIRE(completed);
  CHECK(completed->status_code == 200);
  CHECK(body == R"({"text":"resolved"})");
  CHECK(lookup.started_count() == 1);
  CHECK(lookup.peak_active_count() == 1);
  CHECK(only_request(server).target == "/v1/messages");
}

TEST_CASE(
    "repeated cancellations across distinct hosts respect the DNS concurrency cap") {
  using namespace std::chrono_literals;
  const auto server = serve({.body_chunks = {R"({"text":"recovered"})"}});

  StalledLookup lookup;
  constexpr std::size_t cap = 2;
  CurlTransport transport{
      [&lookup](const std::string_view host) { return lookup(host); }, cap};

  // Fill both resolver slots with distinct stalled hosts and cancel promptly.
  for (std::size_t slot = 0; slot < cap; ++slot) {
    const auto url = "http://slow-" + std::to_string(slot) + ".example:1/";
    std::string body;
    REQUIRE(transport.start(first_turn, request(url), append_to(body)));
    lookup.wait_for_started(slot + 1);
    const auto started = std::chrono::steady_clock::now();
    transport.cancel(first_turn);
    CHECK(std::chrono::steady_clock::now() - started < 500ms);
    CHECK(transport.in_flight() == 0);
  }
  CHECK(lookup.started_count() == cap);
  CHECK(lookup.peak_active_count() == cap);

  // Additional distinct hosts cannot spawn more resolver threads while the cap is
  // full: an uncancelled transfer times out cleanly, and cancelled transfers abort
  // immediately without increasing the active lookup count.
  auto capped_req = request("http://slow-2.example:1/");
  capped_req.timeouts.connect = 30ms;
  {
    std::string body;
    const auto timed_out = perform_on(transport, capped_req, append_to(body));
    REQUIRE_FALSE(timed_out);
    CHECK(timed_out.error().category == ErrorCategory::network);
    CHECK(timed_out.error().message == "transfer timed out");
  }
  for (std::size_t extra = 3; extra < 8; ++extra) {
    const auto url = "http://slow-" + std::to_string(extra) + ".example:1/";
    std::string body;
    REQUIRE(transport.start(first_turn, request(url), append_to(body)));
    const auto started = std::chrono::steady_clock::now();
    transport.cancel(first_turn);
    CHECK(std::chrono::steady_clock::now() - started < 500ms);
    CHECK(transport.in_flight() == 0);
  }
  CHECK(lookup.started_count() == cap);
  CHECK(lookup.peak_active_count() == cap);

  // Once the stalled lookups finish, slots recover and new hosts resolve normally.
  lookup.release_and_drain();
  std::string body;
  const auto recovered = perform_on(
      transport, request(hostname_url(server, "recovered.example")), append_to(body));
  REQUIRE(recovered);
  CHECK(recovered->status_code == 200);
  CHECK(body == R"({"text":"recovered"})");
  CHECK(lookup.started_count() == cap + 1);
}

TEST_CASE("curl transport reports an empty DNS result as a retryable network error") {
  CurlTransport transport{
      [](const std::string_view) -> std::vector<std::string> { return {}; }, 2};
  std::string body;

  const auto result =
      perform_on(transport, request("http://missing.example:1/"), append_to(body));
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::network);
  CHECK(result.error().retryable);
  CHECK(result.error().message == "network transfer failed");
}

TEST_CASE("a stalled DNS lookup does not block another transfer") {
  const auto server = serve({.body_chunks = {R"({"text":"fast"})"}});
  StalledLookup lookup;
  CurlTransport transport{
      [&lookup](const std::string_view host) { return lookup(host); }, 2};

  std::string slow_body;
  std::string fast_body;
  REQUIRE(transport.start(first_turn, request("http://slow.example:1/"),
                          append_to(slow_body)));
  lookup.wait_for_started(1);
  REQUIRE(transport.start(second_turn, request(server.url()), append_to(fast_body)));
  CHECK(transport.in_flight() == 2);

  const auto finished = next_finished(transport);
  CHECK(finished.turn_id == second_turn);
  REQUIRE(finished.result);
  CHECK(finished.result->status_code == 200);
  CHECK(fast_body == R"({"text":"fast"})");
  CHECK(transport.in_flight() == 1);

  transport.cancel(first_turn);
  CHECK(transport.in_flight() == 0);
  lookup.release_and_drain();
}
