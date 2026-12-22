#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <optional>
#include <schemacpp/json.hpp>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

struct TransportRequest {
  std::string url{};
  std::vector<HttpHeader> headers{};
  std::string body{};
  // Namespace the provider adapter uses for Error::provider_detail tokens
  // ("anthropic", "openai"). The transport prefixes a sanitized error-body
  // token with it; empty means no body-derived detail is produced.
  std::string provider_namespace{};
  bool tls_verify_peer{true};
  // Optional PEM CA bundle used instead of libcurl's default trust store.
  std::string ca_bundle_path{};
  // Optional proxy URL handed to libcurl.
  std::string proxy{};
  TransportTimeouts timeouts{};
  ResourceLimits limits{};
};

struct TransportResult {
  std::int32_t status_code{};
  std::string provider_request_id{};
};

// Not std::move_only_function: on macOS clang-tidy reads the kernel against libc++,
// which does not have it.
using BodyChunkSink = std::function<Status(std::string_view)>;

class Transport {
public:
  virtual ~Transport() = default;

  // Blocks until the transfer ends. Raising `shutdown` or `cancelled` ends it at
  // once if wake() is called afterwards; without that, a silent server delays it.
  [[nodiscard]] virtual Result<TransportResult>
  perform(const TransportRequest& request, std::stop_token shutdown,
          const std::atomic<bool>& cancelled, BodyChunkSink& body_sink) = 0;

  // Ends the current wait for the network, or the next one if none is in progress,
  // so a change made before this call is always noticed. The only member that any
  // thread may call at any time.
  virtual void wake() noexcept = 0;
};

namespace transport_policy {

// At most this much of a non-2xx body is retained, and only to extract the
// provider's error token and message.
inline constexpr std::size_t maximum_error_body_bytes = std::size_t{8} * 1024;

[[nodiscard]] bool header_name_equal(std::string_view left,
                                     std::string_view right) noexcept;

[[nodiscard]] std::optional<std::size_t> parse_size(std::string_view value) noexcept;

[[nodiscard]] Status validate_timeouts(const TransportTimeouts& timeouts);

[[nodiscard]] Status validate_request(const TransportRequest& request,
                                      const BodyChunkSink& body_sink);

[[nodiscard]] Status validate_headers(const std::vector<HttpHeader>& headers);

// Appends `chunk` to a retained error body without growing it past
// maximum_error_body_bytes.
void append_error_body(std::string& body, std::string_view chunk);

[[nodiscard]] Error http_error(std::int32_t status, const std::string& request_id);

// http_error plus the provider's token and message from the retained error body.
[[nodiscard]] Error http_error(std::int32_t status, const std::string& request_id,
                               std::string_view body,
                               std::string_view provider_namespace);

// Extracts the provider's own error token from a non-2xx response body.
[[nodiscard]] std::string http_error_detail(std::string_view body,
                                            std::string_view provider_namespace);

// The provider's explanation in a parsed error payload, in any of the shapes
// servers send: `error.message`, a string `error`, `message`, or `detail`. Empty
// when there is none. The text is raw: the worker, which knows the API key,
// cleans it before it leaves the library.
[[nodiscard]] std::string provider_message(const schemacpp::JsonView& payload);

[[nodiscard]] bool valid_provider_token(std::string_view token) noexcept;
[[nodiscard]] std::string sanitize_provider_detail(std::string_view detail);

} // namespace transport_policy

} // namespace harnesscpp::detail
