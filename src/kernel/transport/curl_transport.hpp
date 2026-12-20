#pragma once

#include "kernel/transport/transport.hpp"

#include <cstdint>
#include <harnesscpp/error.hpp>
#include <optional>

namespace harnesscpp::detail {

struct CurlRuntimeCapabilities {
  std::uint32_t version_number{};
  bool thread_safe{};
  bool asynchronous_dns{};
};

[[nodiscard]] Status
validate_curl_runtime_capabilities(CurlRuntimeCapabilities capabilities);

// Initializes libcurl's process-wide state on the first call and reports the
// result. A function-static guard serializes that one attempt and caches its
// result, including a failure; its destructor pairs a successful startup with
// exactly one cleanup at static teardown.
[[nodiscard]] Status curl_global_status();

namespace curl_error {

enum class AbortCause : std::uint8_t {
  none,
  turn_cancelled,
  harness_shutdown,
};

[[nodiscard]] Error cancelled(AbortCause cause);
[[nodiscard]] Error classify(int code, const std::optional<Error>& callback_error,
                             AbortCause abort_cause);

} // namespace curl_error

class CurlTransport final : public Transport {
public:
  CurlTransport();
  ~CurlTransport() override;

  CurlTransport(const CurlTransport&) = delete;
  CurlTransport& operator=(const CurlTransport&) = delete;

  [[nodiscard]] Status status() const;

  [[nodiscard]] Result<TransportResult> perform(const TransportRequest& request,
                                                std::stop_token shutdown,
                                                const std::atomic<bool>& cancelled,
                                                BodyChunkSink& body_sink) override;

private:
  // libcurl declares CURLM as void, so the handle is held as void* to keep
  // <curl/curl.h> out of this header.
  [[nodiscard]] void* multi();

  void* multi_{};
};

} // namespace harnesscpp::detail
