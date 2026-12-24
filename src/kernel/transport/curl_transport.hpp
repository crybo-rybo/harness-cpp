#pragma once

#include "kernel/transport/transport.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

struct DnsResolver;

struct DnsResolverDeleter {
  void operator()(DnsResolver* resolver) const noexcept;
};

using DnsResolverHandle = std::unique_ptr<DnsResolver, DnsResolverDeleter>;

using HostLookup = std::function<std::vector<std::string>(std::string_view)>;

inline constexpr std::size_t default_max_concurrent_dns_lookups = 4;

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

// Refcounted wake target shared with DnsResolver so a finishing lookup thread
// can wake poll() without touching a destroyed multi handle.
struct MultiWake;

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
  // Test seam: injects a host-lookup function and concurrency cap so tests can
  // stall name resolution deterministically without touching the network.
  explicit CurlTransport(HostLookup lookup, std::size_t max_concurrent_lookups =
                                                default_max_concurrent_dns_lookups);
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

  // Moves every transfer forward and returns any that ended. When none ended, waits
  // for the network, for wake(), or until the deadline before returning empty so the
  // caller can handle new commands before driving transfers again.
  [[nodiscard]] std::vector<FinishedTransfer>
  poll(std::chrono::steady_clock::time_point deadline);

  // Ends the current poll()'s wait, or the next one's if none is in progress, so a
  // change made before this call is always noticed.
  void wake() noexcept;

private:
  explicit CurlTransport(DnsResolverHandle resolver);
  [[nodiscard]] Status attach_to_multi(CurlTransfer& transfer);
  void advance_pending_dns(std::vector<FinishedTransfer>& finished,
                           std::chrono::steady_clock::time_point& earliest_deadline);
  void fail_all_transfers(std::vector<FinishedTransfer>& finished);

  std::vector<std::unique_ptr<CurlTransfer>> transfers_{};
  // Created with the transport and never replaced, so wake() can read it from any
  // thread. It also holds libcurl's connection cache, which is what lets a retry
  // or a later turn skip the TCP and TLS handshake. Null if creation failed.
  // libcurl declares CURLM as void, so the handle is held as void* to keep
  // <curl/curl.h> out of this header.
  void* const multi_;
  std::shared_ptr<MultiWake> wake_handle_{};
  DnsResolverHandle resolver_;
};

} // namespace harnesscpp::detail
