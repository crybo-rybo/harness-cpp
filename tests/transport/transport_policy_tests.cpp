#include "kernel/transport/curl_transport.hpp"
#include "kernel/transport/transport.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace {

using harnesscpp::ErrorCategory;
using harnesscpp::HttpHeader;

void check_category(const harnesscpp::Error& error, const ErrorCategory category,
                    const bool retryable, const char* message) {
  CHECK(error.category == category);
  CHECK(error.retryable == retryable);
  CHECK(error.message == message);
}

} // namespace

TEST_CASE("transport request validation rejects incomplete requests") {
  using harnesscpp::detail::transport_policy::validate_request;

  harnesscpp::detail::BodyChunkSink body_sink{
      [](std::string_view) -> harnesscpp::Status { return {}; }};
  auto request = harnesscpp::detail::TransportRequest{
      .url = "https://example.invalid/messages",
  };
  CHECK(validate_request(request, body_sink));

  harnesscpp::detail::BodyChunkSink missing_sink;
  auto result = validate_request(request, missing_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_state);

  request.timeouts.idle = std::chrono::milliseconds::zero();
  result = validate_request(request, body_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_config);

  request.url.clear();
  result = validate_request(request, body_sink);
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::invalid_config);
  CHECK(result.error().message == "transport URL is empty");
}

TEST_CASE("transport timeout validation requires positive bounds") {
  using namespace std::chrono_literals;
  using harnesscpp::detail::transport_policy::validate_timeouts;

  // An unset total transfer bound is the default and is accepted; a set one must
  // be positive like every other bound.
  CHECK(validate_timeouts({}));
  CHECK(validate_timeouts({.transfer = 1ms}));
  for (const auto& timeouts : {
           harnesscpp::TransportTimeouts{.connect = 0ms},
           harnesscpp::TransportTimeouts{.idle = 0ms},
           harnesscpp::TransportTimeouts{.transfer = 0ms},
           harnesscpp::TransportTimeouts{.transfer = -1ms},
           harnesscpp::TransportTimeouts{.shutdown = 0ms},
       }) {
    const auto result = validate_timeouts(timeouts);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::invalid_config);
  }
}

TEST_CASE("transport header validation accepts RFC tokens and rejects injection") {
  using harnesscpp::detail::transport_policy::validate_headers;

  CHECK(validate_headers({}));
  CHECK(validate_headers({HttpHeader{.name = "x!#$%&'*+-.^_`|~", .value = "safe"}}));

  auto result = validate_headers({HttpHeader{.name = "", .value = "safe"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  result = validate_headers({HttpHeader{.name = "bad header", .value = "safe"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  result = validate_headers({HttpHeader{.name = "x-safe", .value = "bad\r\n"}});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);

  // A value is an RFC 9110 field-value: every control byte but tab is rejected,
  // because curl_slist_append takes a C string and an embedded NUL would send a
  // silently truncated header instead of failing here.
  for (const char control : {'\0', '\x01', '\x1f', '\x7f'}) {
    result = validate_headers(
        {HttpHeader{.name = "x-safe", .value = std::string{"a"} + control + "b"}});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::protocol);
  }
  CHECK(validate_headers({HttpHeader{.name = "x-safe", .value = "a\tb"}}));
  // obs-text stays legal, so a UTF-8 value still passes.
  CHECK(validate_headers({HttpHeader{.name = "x-safe", .value = "caf\xc3\xa9"}}));
}

TEST_CASE("transport header names compare case-insensitively") {
  using harnesscpp::detail::transport_policy::header_name_equal;

  CHECK(header_name_equal("Content-Length", "content-length"));
  CHECK_FALSE(header_name_equal("content", "content-length"));
  CHECK_FALSE(header_name_equal("request-ia", "request-id"));
  CHECK_FALSE(header_name_equal("request-ix", "request-id"));
}

TEST_CASE("transport size parsing rejects malformed and overflowing values") {
  using harnesscpp::detail::transport_policy::parse_size;

  CHECK(parse_size("42") == 42);
  CHECK(parse_size(std::to_string(std::numeric_limits<std::size_t>::max())) ==
        std::numeric_limits<std::size_t>::max());
  CHECK_FALSE(parse_size(""));
  CHECK_FALSE(parse_size("12bytes"));
  CHECK_FALSE(parse_size("+1"));
  CHECK_FALSE(parse_size(" 1"));
  CHECK_FALSE(
      parse_size(std::to_string(std::numeric_limits<std::size_t>::max()) + "0"));
}

TEST_CASE("HTTP status policy maps retryability and preserves correlation") {
  using harnesscpp::detail::transport_policy::http_error;

  struct Case {
    std::int32_t status;
    ErrorCategory category;
    bool retryable;
  };
  // Only the 5xx range is treated as a retryable server failure.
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
    const auto error = http_error(test_case.status, "request-1");
    CHECK(error.category == test_case.category);
    CHECK(error.retryable == test_case.retryable);
    CHECK(error.http_status == test_case.status);
    CHECK(error.provider_request_id == "request-1");
  }
}

TEST_CASE("HTTP error detail extracts only a sanitized provider token") {
  using harnesscpp::detail::transport_policy::http_error_detail;

  CHECK(http_error_detail(
            R"({"type":"error","error":{"type":"not_found_error","message":"secret"}})",
            "anthropic") == "anthropic:not_found_error");
  CHECK(
      http_error_detail(
          R"({"error":{"message":"secret","type":"invalid_request_error","code":"model_not_found"}})",
          "openai") == "openai:invalid_request_error");
  CHECK(http_error_detail(R"({"error":{"message":"secret","code":"model_not_found"}})",
                          "openai") == "openai:model_not_found");

  // The body never reaches the detail: anything that is not a clean token in an
  // error object collapses to empty rather than to a placeholder.
  CHECK(http_error_detail("not json at all", "anthropic").empty());
  // A truncated error body is a broken response; empty detail is the safe
  // default, whether the cut lands after a complete token or mid-token.
  CHECK(
      http_error_detail(R"({"error":{"type":"not_found_error")", "anthropic").empty());
  CHECK(http_error_detail(R"({"error":{"type":"not_fou)", "anthropic").empty());
  CHECK(http_error_detail(R"({"error":{"type":"not found"}})", "anthropic").empty());
  CHECK(http_error_detail(R"({"error":{"type":"not-found-error"}})", "anthropic")
            .empty());
  CHECK(http_error_detail(R"({"error":{"type":"not_found_error"}})", "").empty());
  CHECK(http_error_detail(R"({"error":"not_found_error"})", "anthropic").empty());
  CHECK(http_error_detail(R"({"type":"not_found_error"})", "anthropic").empty());
  CHECK(http_error_detail("", "anthropic").empty());
}

TEST_CASE("a retained error body stops growing at the documented cap") {
  using harnesscpp::detail::transport_policy::append_error_body;
  using harnesscpp::detail::transport_policy::http_error;
  using harnesscpp::detail::transport_policy::maximum_error_body_bytes;

  std::string body;
  append_error_body(body, std::string(maximum_error_body_bytes - 1, 'a'));
  append_error_body(body, "bc");
  CHECK(body.size() == maximum_error_body_bytes);
  CHECK(body.back() == 'b');
  append_error_body(body, "d");
  CHECK(body.size() == maximum_error_body_bytes);

  // Truncated JSON bodies must not fall through to the plain-text message path.
  std::string truncated_object;
  append_error_body(truncated_object,
                    R"({"error":{"type":"invalid_request_error","message":")" +
                        std::string(maximum_error_body_bytes, 'x') + R"("}})");
  const auto object_error = http_error(400, "req-1", truncated_object, "openai");
  CHECK(object_error.provider_detail.empty());
  CHECK(object_error.provider_message.empty());

  const auto array_error = http_error(400, "req-2", " [{\"error\":\"cut", "openai");
  CHECK(array_error.provider_detail.empty());
  CHECK(array_error.provider_message.empty());
}

TEST_CASE("provider detail policy accepts only bounded structured identifiers") {
  using harnesscpp::detail::transport_policy::sanitize_provider_detail;

  CHECK(sanitize_provider_detail("anthropic:overloaded_error") ==
        "anthropic:overloaded_error");
  CHECK(sanitize_provider_detail("provider_2:error42") == "provider_2:error42");
  CHECK(sanitize_provider_detail("").empty());
  CHECK(sanitize_provider_detail("missing_namespace").empty());
  CHECK(sanitize_provider_detail(":missing").empty());
  CHECK(sanitize_provider_detail("missing:").empty());
  CHECK(sanitize_provider_detail("too:many:parts").empty());
  CHECK(sanitize_provider_detail("unsafe:value-with-content").empty());
  CHECK(sanitize_provider_detail("p:unsafe value").empty());
  CHECK(sanitize_provider_detail("safe:" + std::string(128, 'x')).empty());

  // The longest identifier that still fits survives unchanged; one byte more
  // is dropped entirely.
  const std::string maximum_detail = "p:" + std::string(126, 'x');
  CHECK(sanitize_provider_detail(maximum_detail) == maximum_detail);
  CHECK(sanitize_provider_detail("p:" + std::string(127, 'x')).empty());
}

TEST_CASE("curl error classification prefers consumer errors and cancellation causes") {
  using harnesscpp::detail::curl_error::AbortCause;
  using harnesscpp::detail::curl_error::classify;

  const harnesscpp::Error callback{
      .category = ErrorCategory::tool,
      .retryable = true,
      .attempt = 3,
      .message = "consumer failed",
      .provider_detail = "provider:safe_code",
      .retry_after = std::chrono::milliseconds{17},
      .turn_id = harnesscpp::TurnId{42},
      .provider_request_id = "body-request",
  };
  const auto preserved =
      classify(CURLE_FILESIZE_EXCEEDED, callback, AbortCause::harness_shutdown);
  CHECK(preserved.category == callback.category);
  CHECK(preserved.message == callback.message);
  CHECK(preserved.provider_detail == callback.provider_detail);
  CHECK(preserved.retryable == callback.retryable);
  CHECK(preserved.retry_after == callback.retry_after);
  CHECK(preserved.turn_id == callback.turn_id);
  CHECK(preserved.attempt == callback.attempt);
  CHECK(preserved.provider_request_id == callback.provider_request_id);

  const auto turn =
      classify(CURLE_COULDNT_CONNECT, std::nullopt, AbortCause::turn_cancelled);
  check_category(turn, ErrorCategory::cancelled, false, "transfer cancelled");

  const auto shutdown = classify(CURLE_OK, std::nullopt, AbortCause::harness_shutdown);
  check_category(shutdown, ErrorCategory::cancelled, false,
                 "transfer cancelled by harness shutdown");
}

TEST_CASE("curl error classification maps transfer codes onto error categories") {
  using harnesscpp::detail::curl_error::AbortCause;
  using harnesscpp::detail::curl_error::classify;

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
      Case{CURLE_BAD_FUNCTION_ARGUMENT, ErrorCategory::protocol,
           "invalid server response", false},
      Case{CURLE_WEIRD_SERVER_REPLY, ErrorCategory::protocol, "invalid server response",
           false},
      Case{CURLE_UNSUPPORTED_PROTOCOL, ErrorCategory::protocol,
           "invalid server response", false},
      Case{CURLE_URL_MALFORMAT, ErrorCategory::protocol, "invalid server response",
           false},
      Case{CURLE_OPERATION_TIMEDOUT, ErrorCategory::network, "transfer timed out",
           true},
      Case{CURLE_COULDNT_CONNECT, ErrorCategory::network, "network transfer failed",
           true},
      Case{CURLE_OK, ErrorCategory::network, "network transfer failed", true},
  };

  for (const auto& test_case : cases) {
    CAPTURE(test_case.code);
    const auto error = classify(test_case.code, std::nullopt, AbortCause::none);
    check_category(error, test_case.category, test_case.retryable, test_case.message);
  }
}
