#include "error.hpp"
#include "http.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <harnesscpp/error.hpp>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#ifdef HARNESSCPP_HAS_SCRIPTED_SERVER
#include <harnesscpp/testing/scripted_server.hpp>
#endif

namespace {

using harnesscpp::ErrorCategory;
using harnesscpp::HttpHeader;
namespace http_policy = harnesscpp::detail::http_policy;

void check_category(const harnesscpp::Error& error, const ErrorCategory category,
                    const bool retryable, const char* message) {
  CHECK(error.category == category);
  CHECK(error.retryable == retryable);
  CHECK(error.message == message);
}

} // namespace

TEST_CASE("HTTP request validation rejects incomplete requests") {
  harnesscpp::detail::BodyChunkSink body_sink{
      [](std::string_view) -> harnesscpp::Status { return {}; }};
  auto request = harnesscpp::detail::HttpRequest{
      .url = "https://example.invalid/messages",
  };
  CHECK(http_policy::validate_request(request, body_sink));

  harnesscpp::detail::BodyChunkSink missing_sink;
  auto result = http_policy::validate_request(request, missing_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_state);

  request.timeouts.idle = std::chrono::milliseconds::zero();
  result = http_policy::validate_request(request, body_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_config);

  request.url.clear();
  result = http_policy::validate_request(request, body_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_config);
  CHECK(result.error().message == "transport URL is empty");
}

TEST_CASE("HTTP timeout validation requires positive bounds") {
  using namespace std::chrono_literals;

  CHECK(http_policy::validate_timeouts({}));
  CHECK(http_policy::validate_timeouts({.transfer = 1ms}));
  for (const auto& timeouts : {
           harnesscpp::TransportTimeouts{.connect = 0ms},
           harnesscpp::TransportTimeouts{.idle = 0ms},
           harnesscpp::TransportTimeouts{.transfer = 0ms},
           harnesscpp::TransportTimeouts{.transfer = -1ms},
       }) {
    const auto result = http_policy::validate_timeouts(timeouts);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::invalid_config);
  }
}

TEST_CASE("HTTP header validation accepts RFC tokens and rejects injection") {
  CHECK(http_policy::validate_headers({}));
  CHECK(http_policy::validate_headers(
      {HttpHeader{.name = "x!#$%&'*+-.^_`|~", .value = "safe"}}));

  auto result =
      http_policy::validate_headers({HttpHeader{.name = "", .value = "safe"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  result = http_policy::validate_headers(
      {HttpHeader{.name = "bad header", .value = "safe"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  result =
      http_policy::validate_headers({HttpHeader{.name = "x-safe", .value = "bad\r\n"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  for (const char control : {'\0', '\x01', '\x1f', '\x7f'}) {
    result = http_policy::validate_headers(
        {HttpHeader{.name = "x-safe", .value = std::string{"a"} + control + "b"}});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::protocol);
  }
  CHECK(http_policy::validate_headers({HttpHeader{.name = "x-safe", .value = "a\tb"}}));
  CHECK(http_policy::validate_headers(
      {HttpHeader{.name = "x-safe", .value = "caf\xc3\xa9"}}));
}

TEST_CASE("HTTP header names compare case-insensitively") {
  CHECK(http_policy::header_name_equal("Content-Length", "content-length"));
  CHECK_FALSE(http_policy::header_name_equal("content", "content-length"));
  CHECK_FALSE(http_policy::header_name_equal("request-ia", "request-id"));
}

TEST_CASE("HTTP size parsing rejects malformed and overflowing values") {
  CHECK(http_policy::parse_size("42") == 42);
  CHECK(http_policy::parse_size(
            std::to_string(std::numeric_limits<std::size_t>::max())) ==
        std::numeric_limits<std::size_t>::max());
  CHECK_FALSE(http_policy::parse_size(""));
  CHECK_FALSE(http_policy::parse_size("12bytes"));
  CHECK_FALSE(http_policy::parse_size("+1"));
  CHECK_FALSE(http_policy::parse_size(" 1"));
  CHECK_FALSE(http_policy::parse_size(
      std::to_string(std::numeric_limits<std::size_t>::max()) + "0"));
}

TEST_CASE("HTTP status policy maps categories and preserves correlation") {
  struct Case {
    std::int32_t status;
    ErrorCategory category;
    bool retryable;
  };
  constexpr std::array cases{
      Case{401, ErrorCategory::authentication, false},
      Case{403, ErrorCategory::authentication, false},
      Case{429, ErrorCategory::rate_limit, true},
      Case{301, ErrorCategory::protocol, false},
      Case{499, ErrorCategory::protocol, false},
      Case{500, ErrorCategory::network, true},
      Case{599, ErrorCategory::network, true},
      Case{600, ErrorCategory::protocol, false},
  };

  for (const auto& test_case : cases) {
    CAPTURE(test_case.status);
    const auto error = http_policy::http_error(test_case.status, "request-1");
    CHECK(error.category == test_case.category);
    CHECK(error.retryable == test_case.retryable);
    CHECK(error.http_status == test_case.status);
    CHECK(error.provider_request_id == "request-1");
  }
}

TEST_CASE("HTTP error detail extracts only a sanitized provider token") {
  CHECK(http_policy::http_error_detail(
            R"({"type":"error","error":{"type":"not_found_error","message":"secret"}})",
            "anthropic") == "anthropic:not_found_error");
  CHECK(
      http_policy::http_error_detail(
          R"({"error":{"message":"secret","type":"invalid_request_error","code":"model_not_found"}})",
          "openai") == "openai:invalid_request_error");
  CHECK(http_policy::http_error_detail(
            R"({"error":{"message":"secret","code":"model_not_found"}})", "openai") ==
        "openai:model_not_found");

  CHECK(http_policy::http_error_detail("not json at all", "anthropic").empty());
  CHECK(http_policy::http_error_detail(R"({"error":{"type":"not_found_error")",
                                       "anthropic")
            .empty());
  CHECK(http_policy::http_error_detail(R"({"error":{"type":"not found"}})", "anthropic")
            .empty());
  CHECK(http_policy::http_error_detail(R"({"error":{"type":"not-found-error"}})",
                                       "anthropic")
            .empty());
  CHECK(http_policy::http_error_detail(R"({"error":{"type":"not_found_error"}})", "")
            .empty());
}

TEST_CASE("retained error body stops growing at cap and never leaks truncated JSON") {
  std::string body;
  http_policy::append_error_body(
      body, std::string(http_policy::maximum_error_body_bytes - 1, 'a'));
  http_policy::append_error_body(body, "bc");
  CHECK(body.size() == http_policy::maximum_error_body_bytes);
  CHECK(body.back() == 'b');

  std::string truncated_object;
  http_policy::append_error_body(
      truncated_object, R"({"error":{"type":"invalid_request_error","message":")" +
                            std::string(http_policy::maximum_error_body_bytes, 'x') +
                            R"("}})");
  const auto object_error =
      http_policy::http_error(400, "req-1", truncated_object, "openai");
  CHECK(object_error.provider_detail.empty());
  CHECK(object_error.provider_message.empty());
}

TEST_CASE("provider detail policy accepts only bounded structured identifiers") {
  CHECK(http_policy::sanitize_provider_detail("anthropic:overloaded_error") ==
        "anthropic:overloaded_error");
  CHECK(http_policy::sanitize_provider_detail("provider_2:error42") ==
        "provider_2:error42");
  CHECK(http_policy::sanitize_provider_detail("").empty());
  CHECK(http_policy::sanitize_provider_detail("missing_namespace").empty());
  CHECK(http_policy::sanitize_provider_detail("too:many:parts").empty());
  CHECK(http_policy::sanitize_provider_detail("unsafe:value-with-content").empty());
  const std::string maximum_detail = "p:" + std::string(126, 'x');
  CHECK(http_policy::sanitize_provider_detail(maximum_detail) == maximum_detail);
  CHECK(http_policy::sanitize_provider_detail("p:" + std::string(127, 'x')).empty());
}

TEST_CASE("curl error classification prefers callback error and maps transfer codes") {
  const harnesscpp::Error callback{
      .category = ErrorCategory::tool,
      .retryable = true,
      .message = "consumer failed",
      .provider_detail = "provider:safe_code",
      .provider_request_id = "body-request",
  };
  const auto preserved =
      http_policy::classify_curl_error(CURLE_FILESIZE_EXCEEDED, callback);
  CHECK(preserved.category == callback.category);
  CHECK(preserved.message == callback.message);
  CHECK(preserved.provider_detail == callback.provider_detail);
  CHECK(preserved.provider_request_id == callback.provider_request_id);

  struct Case {
    CURLcode code;
    ErrorCategory category;
    const char* message;
    bool retryable;
  };
  constexpr std::array cases{
      Case{CURLE_FILESIZE_EXCEEDED, ErrorCategory::resource_limit,
           "response exceeds configured limit", false},
      Case{CURLE_PEER_FAILED_VERIFICATION, ErrorCategory::protocol,
           "TLS verification failed", false},
      Case{CURLE_SSL_CERTPROBLEM, ErrorCategory::protocol, "TLS verification failed",
           false},
      Case{CURLE_SSL_CACERT_BADFILE, ErrorCategory::protocol, "TLS verification failed",
           false},
      Case{CURLE_SSL_ISSUER_ERROR, ErrorCategory::protocol, "TLS verification failed",
           false},
      Case{CURLE_WEIRD_SERVER_REPLY, ErrorCategory::protocol, "invalid server response",
           false},
      Case{CURLE_URL_MALFORMAT, ErrorCategory::protocol, "invalid server response",
           false},
      Case{CURLE_OPERATION_TIMEDOUT, ErrorCategory::network, "transfer timed out",
           true},
      Case{CURLE_COULDNT_CONNECT, ErrorCategory::network, "network transfer failed",
           true},
  };
  for (const auto& test_case : cases) {
    CAPTURE(test_case.code);
    const auto error = http_policy::classify_curl_error(test_case.code, std::nullopt);
    check_category(error, test_case.category, test_case.retryable, test_case.message);
  }
}

TEST_CASE("secret redaction cleans control bytes, respects short token boundaries, "
          "and bounds provider_message") {
  harnesscpp::Error error{
      .category = ErrorCategory::network,
      .message = "key sk-sec\x01ret-12345 leaked",
      .provider_detail = "openai:sk-sec\x01ret-12345",
      .provider_message = "\x1b[31m  bad\r\nkey\tsk-sec\x01ret-12345  ",
      .provider_request_id = "req-sk-sec\x01ret-12345",
  };
  harnesscpp::detail::redact_error(error, "sk-secret-12345");
  CHECK(error.message == "key [redacted] leaked");
  CHECK(error.provider_detail.empty());
  CHECK(error.provider_request_id.empty());
  CHECK(error.provider_message == "[31m  bad key [redacted]");
  const auto described = harnesscpp::describe(error);
  CHECK_FALSE(described.contains("sk-secret-12345"));
  CHECK(described.contains("[redacted]"));

  // Short secret (<8 chars) only matches on non-alphanumeric boundaries.
  harnesscpp::Error short_key{
      .category = ErrorCategory::network,
      .provider_message = "example x and x!",
  };
  harnesscpp::detail::redact_error(short_key, "x");
  CHECK(short_key.provider_message == "example [redacted] and [redacted]!");
}

TEST_CASE("request ID sanitizer bounds length, drops unsafe or key-bearing IDs, "
          "and preserves safe IDs") {
  using harnesscpp::detail::maximum_request_id_bytes;
  using harnesscpp::detail::sanitize_request_id;

  CHECK(sanitize_request_id("req_011CPY-test.1:2/3+a=", "sk-secret-12345") ==
        "req_011CPY-test.1:2/3+a=");
  const std::string exact_max(maximum_request_id_bytes, 'a');
  CHECK(sanitize_request_id(exact_max) == exact_max);
  CHECK(sanitize_request_id(std::string(maximum_request_id_bytes + 1, 'a')).empty());
  CHECK(sanitize_request_id(std::string(20'000, 'a')).empty());
  CHECK(sanitize_request_id("req-sk-sec\x01ret-12345", "sk-secret-12345").empty());
  CHECK(sanitize_request_id("req-sk-secret-12345", "sk-secret-12345").empty());
  CHECK(sanitize_request_id("req with space").empty());
  CHECK(sanitize_request_id("req)injected").empty());
  CHECK(sanitize_request_id("req\xc2\x85"
                            "c1")
            .empty());

  // describe() also drops oversized or control-bearing request IDs even on raw Errors,
  // and cleans CRLF, tabs, C0/C1 controls, invalid UTF-8, and trailing spaces.
  const harnesscpp::Error huge{
      .category = ErrorCategory::protocol,
      .message = "boom\r\n\t\x1b\xc2\x85\xffok  ",
      .provider_message = "caf\xc3\xa9\nline2  ",
      .provider_request_id = std::string(20'000, 'x'),
  };
  CHECK(harnesscpp::describe(huge) == "protocol: boom  ok  : caf\xc3\xa9 line2");

  const harnesscpp::Error safe{
      .category = ErrorCategory::network,
      .http_status = 503,
      .message = "overloaded",
      .provider_detail = "anthropic:overloaded_error",
      .provider_message = "try again",
      .provider_request_id = "req_safe-1.2",
  };
  CHECK(harnesscpp::describe(safe) ==
        "network: overloaded (HTTP 503, anthropic:overloaded_error, request "
        "req_safe-1.2): try again");
}

#ifdef HARNESSCPP_HAS_SCRIPTED_SERVER
TEST_CASE("blocking http_post enforces max_response_bytes and transfer timeout") {
  using namespace std::chrono_literals;
  auto server = harnesscpp::testing::ScriptedServer::create();
  REQUIRE(server);

  // 1) Oversized response fails with resource_limit.
  server->enqueue({.body_chunks = {std::string(512, 'a')}});
  auto oversized = harnesscpp::detail::http_post(
      {
          .url = server->url() + "/v1/chat/completions",
          .body = "{}",
          .max_response_bytes = 256,
      },
      [](std::string_view) -> harnesscpp::Status { return {}; });
  REQUIRE_FALSE(oversized);
  CHECK(oversized.error().category == ErrorCategory::resource_limit);

  // 2) Held response times out under transfer timeout.
  server->enqueue({.hold = true});
  auto timed_out = harnesscpp::detail::http_post(
      {
          .url = server->url() + "/v1/chat/completions",
          .body = "{}",
          .timeouts = {.connect = 2s, .idle = 2s, .transfer = 200ms},
      },
      [](std::string_view) -> harnesscpp::Status { return {}; });
  REQUIRE_FALSE(timed_out);
  CHECK(timed_out.error().category == ErrorCategory::network);
  CHECK(timed_out.error().message == "transfer timed out");
}
#endif
