#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

struct HttpRequest {
  std::string url{};
  std::vector<HttpHeader> headers{};
  std::string body{};
  std::string provider_namespace{};
  bool tls_verify_peer{true};
  std::string ca_bundle_path{};
  std::string proxy{};
  TransportTimeouts timeouts{};
  std::size_t max_response_bytes{std::size_t{8} * 1024 * 1024};
};

struct HttpResult {
  std::int32_t status_code{};
  std::string provider_request_id{};
};

// Uses std::function so C++23 clang-tidy builds stay portable.
using BodyChunkSink = std::function<Status(std::string_view)>;

namespace http_policy {

inline constexpr std::size_t maximum_error_body_bytes = std::size_t{8} * 1024;

[[nodiscard]] bool header_name_equal(std::string_view left,
                                     std::string_view right) noexcept;

[[nodiscard]] std::optional<std::size_t> parse_size(std::string_view value) noexcept;

[[nodiscard]] Status validate_timeouts(const TransportTimeouts& timeouts);

[[nodiscard]] Status validate_request(const HttpRequest& request,
                                      const BodyChunkSink& body_sink);

[[nodiscard]] Status validate_headers(const std::vector<HttpHeader>& headers);

void append_error_body(std::string& body, std::string_view chunk);

[[nodiscard]] Error http_error(std::int32_t status, const std::string& request_id);

[[nodiscard]] Error http_error(std::int32_t status, const std::string& request_id,
                               std::string_view body,
                               std::string_view provider_namespace);

[[nodiscard]] std::string http_error_detail(std::string_view body,
                                            std::string_view provider_namespace);

[[nodiscard]] std::string provider_message(const schemacpp::JsonView& payload);

[[nodiscard]] bool valid_provider_token(std::string_view token) noexcept;
[[nodiscard]] std::string sanitize_provider_detail(std::string_view detail);

[[nodiscard]] Error classify_curl_error(int curl_code,
                                        const std::optional<Error>& callback_error);

} // namespace http_policy

// Initializes libcurl process-wide state once and verifies the minimum version.
[[nodiscard]] Status init_http_client();

// Performs one blocking HTTP POST on the caller's thread via libcurl's easy API.
[[nodiscard]] Result<HttpResult> http_post(const HttpRequest& request,
                                           const BodyChunkSink& body_sink);

} // namespace harnesscpp::detail
