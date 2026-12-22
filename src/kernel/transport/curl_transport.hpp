#pragma once

#include "kernel/transport/transport.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <memory>
#include <optional>
#include <vector>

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

[[nodiscard]] Error classify(int code, const std::optional<Error>& callback_error);

} // namespace curl_error

// One transfer in flight, with everything libcurl keeps pointers to.
struct CurlTransfer;

// A transfer that ended by itself: the response's metadata, or why it failed.
struct FinishedTransfer {
  TurnId turn_id{};
  Result<TransportResult> result{};
};

// Runs HTTP requests side by side, at most one for each turn. It belongs to the worker
// thread: only wake() may be called from another one while the worker runs.
class CurlTransport final {
public:
  CurlTransport();
  ~CurlTransport();

  CurlTransport(const CurlTransport&) = delete;
  CurlTransport& operator=(const CurlTransport&) = delete;

  // Whether construction succeeded.
  [[nodiscard]] Status status() const;

  // Begins a transfer; poll() moves it forward. `body_sink` receives the body of a
  // successful response, piece by piece, inside poll(). An error it returns or throws
  // ends this transfer only.
  [[nodiscard]] Status start(TurnId turn_id, TransportRequest request,
                             BodyChunkSink body_sink);

  // Drops the turn's transfer, if there is one, without waiting for the server. poll()
  // does not report it.
  void cancel(TurnId turn_id) noexcept;

  [[nodiscard]] std::size_t in_flight() const noexcept;

  // Waits for the network, for wake() or until the deadline, then moves every transfer
  // forward and returns those that ended.
  [[nodiscard]] std::vector<FinishedTransfer>
  poll(std::chrono::steady_clock::time_point deadline);

  // Ends the current poll()'s wait, or the next one's if none is in progress, so a
  // change made before this call is always noticed.
  void wake() noexcept;

private:
  std::vector<std::unique_ptr<CurlTransfer>> transfers_{};
  // Created with the transport and never replaced, so wake() can read it from any
  // thread. It also holds libcurl's connection cache, which is what lets a retry
  // or a later turn skip the TCP and TLS handshake. Null if creation failed.
  // libcurl declares CURLM as void, so the handle is held as void* to keep
  // <curl/curl.h> out of this header.
  void* const multi_;
};

} // namespace harnesscpp::detail
