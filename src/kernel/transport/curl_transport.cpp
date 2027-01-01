#include "kernel/kernel.hpp"

#include "kernel/transport/curl_transport.hpp"

#include "kernel/error.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

constexpr auto minimum_curl_version = CURL_VERSION_BITS(7, 84, 0);
constexpr std::size_t maximum_request_id_bytes = 256;

// curl_multi_poll cannot be told to wait forever, but nothing depends on this value:
// wake() ends the wait, and libcurl shortens it to its own next timer, which the
// connect and idle bounds of a transfer always keep armed.
constexpr auto longest_wait = std::chrono::milliseconds{60'000};

struct EasyDeleter {
  void operator()(CURL* easy) const noexcept { curl_easy_cleanup(easy); }
};

using EasyHandle = std::unique_ptr<CURL, EasyDeleter>;

struct HeaderListDeleter {
  void operator()(curl_slist* list) const noexcept { curl_slist_free_all(list); }
};

using HeaderList = std::unique_ptr<curl_slist, HeaderListDeleter>;

struct CurlUrlDeleter {
  void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};

using CurlUrl = std::unique_ptr<CURLU, CurlUrlDeleter>;

struct CurlStringDeleter {
  void operator()(char* value) const noexcept { curl_free(value); }
};

using CurlString = std::unique_ptr<char, CurlStringDeleter>;

struct AddrInfoDeleter {
  void operator()(addrinfo* info) const noexcept { freeaddrinfo(info); }
};

using AddrInfoList = std::unique_ptr<addrinfo, AddrInfoDeleter>;

} // namespace

struct MultiWake final {
  std::mutex mutex{};
  CURLM* multi{};

  explicit MultiWake(CURLM* handle) noexcept : multi(handle) {}

  void wake() noexcept {
    const std::scoped_lock lock{mutex};
    if (multi != nullptr) {
      static_cast<void>(curl_multi_wakeup(multi));
    }
  }

  void detach() noexcept {
    const std::scoped_lock lock{mutex};
    multi = nullptr;
  }
};

struct ResolveTarget {
  std::string host{};
  std::string port{};
};

struct DnsLookup {
  std::vector<std::string> addresses{};
  std::chrono::steady_clock::time_point expires{
      std::chrono::steady_clock::time_point::max()};
  bool done{false};
};

struct PendingDns {
  ResolveTarget target{};
  std::chrono::steady_clock::time_point deadline{};
  std::shared_ptr<DnsLookup> lookup{};
};

// Never moved while its easy handle exists, because the handle points into it.
struct CurlTransfer {
  CurlTransfer() = default;
  // Leaving the multi handle returns a finished transfer's connection to the cache for
  // the next one, and closes that of an unfinished one. It has to happen before the
  // easy handle is freed.
  ~CurlTransfer() {
    if (multi != nullptr) {
      static_cast<void>(curl_multi_remove_handle(multi, easy.get()));
    }
  }

  CurlTransfer(const CurlTransfer&) = delete;
  CurlTransfer& operator=(const CurlTransfer&) = delete;

  TurnId turn_id{};
  std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
  TransportRequest request{};
  BodyChunkSink body_sink{};
  HeaderList headers{};
  HeaderList resolve_list{};
  std::optional<PendingDns> dns{};
  std::size_t received_bytes{};
  std::int32_t status_code{};
  std::string provider_request_id{};
  std::vector<std::string> retry_after_values{};
  std::optional<Error> callback_error{};
  // Bounded prefix of a non-2xx body, retained only long enough to extract the
  // provider's error token and message. Never delivered to the sink.
  std::string error_body{};
  EasyHandle easy{};
  // Set once the easy handle has joined it.
  CURLM* multi{};
};

namespace {

[[nodiscard]] bool valid_header_name(const std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  return std::ranges::all_of(name, [](const char character) {
    const auto value = static_cast<unsigned char>(character);
    constexpr std::string_view punctuation{"!#$%&'*+-.^_`|~"};
    return std::isalnum(value) != 0 ||
           punctuation.find(character) != std::string_view::npos;
  });
}

// RFC 9110 field-value: printable ASCII, horizontal tab, and obs-text
// (0x80-0xFF). Rejecting every other control byte matters beyond CR and LF
// because the value reaches curl_slist_append as a C string, so an embedded NUL
// would silently truncate the header rather than fail validation.
[[nodiscard]] bool valid_header_value(const std::string_view value) noexcept {
  return std::ranges::none_of(value, [](const char character) {
    const auto byte = static_cast<unsigned char>(character);
    return (byte < 0x20U && byte != '\t') || byte == 0x7FU;
  });
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())) != 0) {
    value.remove_prefix(1);
  }
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.remove_suffix(1);
  }
  return value;
}

// Returns the provider's own error identifier: the string at error.type, or
// error.code when type is absent or not a string.
[[nodiscard]] std::string_view
error_token(const schemacpp::JsonView& document) noexcept {
  const auto error = document.find("error");
  if (!error) {
    return {};
  }
  for (const auto name : {"type", "code"}) {
    const auto field = error->find(name);
    if (const auto token = field ? field->string() : std::nullopt) {
      return *token;
    }
  }
  return {};
}

[[nodiscard]] std::string
detail_from_document(const schemacpp::JsonView& document,
                     const std::string_view provider_namespace) {
  if (provider_namespace.empty()) {
    return {};
  }
  const auto token = error_token(document);
  if (token.empty()) {
    return {};
  }
  return transport_policy::sanitize_provider_detail(std::string{provider_namespace} +
                                                    ":" + std::string{token});
}

// The explanation in a retained error body. A server that is not a model API, which
// a wrong base_url reaches, answers in plain text or with a web page, and a JSON
// body past the retention cap arrives truncated; only plain text says anything in
// one line.
[[nodiscard]] std::string body_message(const std::string_view body,
                                       const schemacpp::JsonView* document) {
  if (document != nullptr) {
    return transport_policy::provider_message(*document);
  }
  const auto trimmed = trim(body);
  if (trimmed.empty() || trimmed.starts_with('<') || trimmed.starts_with('{') ||
      trimmed.starts_with('[')) {
    return {};
  }
  return std::string{body};
}

// Header and body bytes count against the same budget.
[[nodiscard]] Status account_bytes(CurlTransfer& transfer, const std::size_t bytes) {
  const auto limit = transfer.request.limits.max_response_bytes;
  if (transfer.received_bytes > limit || bytes > limit - transfer.received_bytes) {
    return std::unexpected(
        make_error(ErrorCategory::resource_limit, "response exceeds configured limit"));
  }
  transfer.received_bytes += bytes;
  return {};
}

[[nodiscard]] std::optional<std::int32_t> read_response_code(CURL* easy) noexcept {
  long response_code{};
  if (curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &response_code) != CURLE_OK ||
      response_code <= 0 || response_code > std::numeric_limits<std::int32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<std::int32_t>(response_code);
}

// Resolve dates at the end of the transfer. CURLINFO_RETRY_AFTER can retain
// interim values, discard explicit zeroes and clamp delays before RetryPolicy
// sees them. Only the first valid field of the final response applies.
[[nodiscard]] std::optional<std::chrono::milliseconds>
read_retry_after(const std::vector<std::string>& values) {
  using Millis = std::chrono::milliseconds;
  const auto delay = [](const std::uintmax_t seconds) {
    constexpr auto max_seconds = std::numeric_limits<Millis::rep>::max() / 1000;
    const auto bounded = std::min<std::uintmax_t>(seconds, max_seconds);
    return Millis{static_cast<Millis::rep>(bounded) * 1000};
  };
  for (const auto& value : values) {
    if (const auto seconds = transport_policy::parse_size(value)) {
      return delay(*seconds);
    }
    const auto date = curl_getdate(value.c_str(), nullptr);
    if (date >= 0) {
      const auto now = std::time(nullptr);
      if (now >= 0) {
        return date > now ? delay(static_cast<std::uintmax_t>(date - now))
                          : Millis::zero();
      }
    }
  }
  return std::nullopt;
}

// Runs one libcurl data callback. A failure, returned or thrown, is recorded on
// the transfer and reported to libcurl as a short write, which aborts the
// transfer; no exception crosses back into C.
template <typename Accept>
[[nodiscard]] std::size_t guarded_callback(void* userdata, const std::string_view data,
                                           const char* exception_message,
                                           Accept accept) noexcept {
  auto& transfer = *static_cast<CurlTransfer*>(userdata);
  try {
    auto status = accept(transfer, data);
    if (!status) {
      transfer.callback_error = std::move(status.error());
      return 0;
    }
    return data.size();
  } catch (...) {
    transfer.callback_error = make_error(ErrorCategory::protocol, exception_message);
    return 0;
  }
}

[[nodiscard]] Status accept_header(CurlTransfer& transfer,
                                   const std::string_view line) {
  if (auto status = account_bytes(transfer, line.size()); !status) {
    return status;
  }
  const auto field = trim(line);
  if (field.empty()) {
    return {};
  }
  // Libcurl reports status lines, fields and trailers in wire order. Reset only
  // response metadata, never the combined byte count, at each status line.
  if (field.starts_with("HTTP/")) {
    transfer.status_code = 0;
    transfer.provider_request_id.clear();
    transfer.retry_after_values.clear();
    return {};
  }
  const auto colon = field.find(':');
  const auto name = trim(field.substr(0, colon));
  if (colon == std::string_view::npos || name.empty()) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "malformed response header"));
  }
  const auto value = trim(field.substr(colon + 1));
  if (transport_policy::header_name_equal(name, "content-length")) {
    const auto length = transport_policy::parse_size(value);
    if (!length) {
      return std::unexpected(
          make_error(ErrorCategory::protocol, "invalid response length"));
    }
    if (*length > transfer.request.limits.max_response_bytes) {
      return std::unexpected(make_error(ErrorCategory::resource_limit,
                                        "response exceeds configured limit"));
    }
  } else if (transport_policy::header_name_equal(name, "retry-after")) {
    transfer.retry_after_values.emplace_back(value);
  } else if (transport_policy::header_name_equal(name, "request-id") ||
             transport_policy::header_name_equal(name, "x-request-id") ||
             transport_policy::header_name_equal(name, "anthropic-request-id")) {
    if (value.size() > maximum_request_id_bytes) {
      return std::unexpected(make_error(ErrorCategory::protocol,
                                        "provider request identifier is too large"));
    }
    transfer.provider_request_id = value;
  }
  return {};
}

[[nodiscard]] Status accept_body(CurlTransfer& transfer, const std::string_view chunk) {
  if (transfer.status_code == 0) {
    const auto code = read_response_code(transfer.easy.get());
    if (!code) {
      return std::unexpected(
          make_error(ErrorCategory::protocol, "missing HTTP response status"));
    }
    transfer.status_code = *code;
  }
  if (auto status = account_bytes(transfer, chunk.size()); !status) {
    return status;
  }
  if (transfer.status_code < 200 || transfer.status_code >= 300) {
    transport_policy::append_error_body(transfer.error_body, chunk);
    return {};
  }
  auto status = transfer.body_sink(chunk);
  if (!status) {
    auto error = std::move(status.error());
    if (error.message.empty()) {
      error.message = "response consumer rejected response data";
    }
    error.provider_detail =
        transport_policy::sanitize_provider_detail(error.provider_detail);
    return std::unexpected(std::move(error));
  }
  return {};
}

std::size_t header_callback(char* data, const std::size_t size, const std::size_t count,
                            void* userdata) noexcept {
  return guarded_callback(userdata, std::string_view{data, size * count},
                          "response header processing failed", accept_header);
}

std::size_t body_callback(char* data, const std::size_t size, const std::size_t count,
                          void* userdata) noexcept {
  return guarded_callback(userdata, std::string_view{data, size * count},
                          "response body processing failed", accept_body);
}

[[nodiscard]] Result<HeaderList> build_headers(const std::vector<HttpHeader>& headers) {
  if (auto status = transport_policy::validate_headers(headers); !status) {
    return std::unexpected(std::move(status.error()));
  }
  HeaderList list;
  for (const auto& header : headers) {
    auto* raw = list.get();
    auto* appended =
        curl_slist_append(raw, (header.name + ": " + header.value).c_str());
    if (appended == nullptr) {
      return std::unexpected(make_error(ErrorCategory::resource_limit,
                                        "request header allocation failed"));
    }
    if (raw == nullptr) {
      list.reset(appended);
    }
  }
  return list;
}

// A millisecond count clamped to what libcurl's `long` parameter holds.
[[nodiscard]] long
saturated_milliseconds(const std::chrono::milliseconds value) noexcept {
  using Rep = std::chrono::milliseconds::rep;
  return static_cast<long>(
      std::min<Rep>(value.count(), static_cast<Rep>(std::numeric_limits<long>::max())));
}

// Curl expresses the low-speed (idle) bound in whole seconds, so a sub-second
// value rounds up rather than disabling the bound.
[[nodiscard]] long
idle_timeout_seconds(const std::chrono::milliseconds value) noexcept {
  using Rep = std::chrono::seconds::rep;
  const auto seconds = std::chrono::ceil<std::chrono::seconds>(value).count();
  return std::max(1L,
                  static_cast<long>(std::min<Rep>(
                      seconds, static_cast<Rep>(std::numeric_limits<long>::max()))));
}

[[nodiscard]] CurlString curl_url_part(CURLU* url, const CURLUPart part,
                                       const unsigned int flags = 0) noexcept {
  char* raw = nullptr;
  if (curl_url_get(url, part, &raw, flags) != CURLUE_OK) {
    return nullptr;
  }
  return CurlString{raw};
}

[[nodiscard]] bool is_ip_literal(const std::string& host) noexcept {
  if (host.empty() || host.front() == '[') {
    return true;
  }
  in_addr ipv4{};
  in6_addr ipv6{};
  return inet_pton(AF_INET, host.c_str(), &ipv4) == 1 ||
         inet_pton(AF_INET6, host.c_str(), &ipv6) == 1;
}

[[nodiscard]] bool has_env_proxy(const std::string_view scheme) noexcept {
  const auto non_empty = [](const char* name) noexcept {
    const CurlString value{curl_getenv(name)};
    return value != nullptr && value.get()[0] != '\0';
  };
  if (non_empty("all_proxy") || non_empty("ALL_PROXY")) {
    return true;
  }
  if (scheme == "https") {
    return non_empty("https_proxy") || non_empty("HTTPS_PROXY");
  }
  return non_empty("http_proxy") || non_empty("HTTP_PROXY");
}

[[nodiscard]] std::string lowercase_ascii(std::string value) noexcept {
  for (char& character : value) {
    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  return value;
}

// Extracts the non-literal host and port for direct HTTP(S) transfers so
// DnsResolver can bound and deduplicate getaddrinfo() calls. Malformed URLs,
// unsupported schemes, IP literals, and proxied requests pass through to libcurl.
[[nodiscard]] std::optional<ResolveTarget>
extract_resolve_target(const TransportRequest& request) {
  if (!request.proxy.empty()) {
    return std::nullopt;
  }
  const CurlUrl url{curl_url()};
  if (!url ||
      curl_url_set(url.get(), CURLUPART_URL, request.url.c_str(), 0) != CURLUE_OK) {
    return std::nullopt;
  }
  const auto scheme = curl_url_part(url.get(), CURLUPART_SCHEME);
  const auto host = curl_url_part(url.get(), CURLUPART_HOST);
  const auto port = curl_url_part(url.get(), CURLUPART_PORT, CURLU_DEFAULT_PORT);
  if (!scheme || !host || !port) {
    return std::nullopt;
  }
  const std::string_view scheme_view{scheme.get()};
  if ((scheme_view != "http" && scheme_view != "https") || has_env_proxy(scheme_view)) {
    return std::nullopt;
  }
  std::string host_name{host.get()};
  if (is_ip_literal(host_name) || host_name.find(':') != std::string::npos) {
    return std::nullopt;
  }
  return ResolveTarget{
      .host = lowercase_ascii(std::move(host_name)),
      .port = std::string{port.get()},
  };
}

[[nodiscard]] std::optional<std::string> format_address(const addrinfo& entry) {
  std::array<char, INET6_ADDRSTRLEN> buffer{};
  if (entry.ai_family == AF_INET && entry.ai_addrlen >= sizeof(sockaddr_in)) {
    sockaddr_in address{};
    std::memcpy(&address, entry.ai_addr, sizeof(address));
    if (inet_ntop(AF_INET, &address.sin_addr, buffer.data(),
                  static_cast<socklen_t>(buffer.size())) != nullptr) {
      return std::string{buffer.data()};
    }
  } else if (entry.ai_family == AF_INET6 && entry.ai_addrlen >= sizeof(sockaddr_in6)) {
    sockaddr_in6 address{};
    std::memcpy(&address, entry.ai_addr, sizeof(address));
    if (inet_ntop(AF_INET6, &address.sin6_addr, buffer.data(),
                  static_cast<socklen_t>(buffer.size())) != nullptr) {
      return "[" + std::string{buffer.data()} + "]";
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::vector<std::string> system_host_lookup(const std::string_view host) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* raw = nullptr;
  const std::string host_name{host};
  if (getaddrinfo(host_name.c_str(), nullptr, &hints, &raw) != 0 || raw == nullptr) {
    return {};
  }
  const AddrInfoList list{raw};
  std::vector<std::string> addresses;
  for (const addrinfo* cursor = list.get(); cursor != nullptr;
       cursor = cursor->ai_next) {
    if (auto formatted = format_address(*cursor);
        formatted && std::ranges::find(addresses, *formatted) == addresses.end()) {
      addresses.push_back(std::move(*formatted));
    }
  }
  return addresses;
}

// Prefix '+' inserts a normal TTL-bounded cache entry into libcurl rather than
// pinning the resolved addresses for the lifetime of the multi handle.
[[nodiscard]] Result<HeaderList>
build_resolve_list(const ResolveTarget& target,
                   const std::vector<std::string>& addresses) {
  std::string entry = "+" + target.host + ":" + target.port + ":";
  for (std::size_t index = 0; index < addresses.size(); ++index) {
    if (index > 0) {
      entry.push_back(',');
    }
    entry.append(addresses[index]);
  }
  HeaderList list{curl_slist_append(nullptr, entry.c_str())};
  if (!list) {
    return std::unexpected(make_error(ErrorCategory::resource_limit,
                                      "host resolution list allocation failed"));
  }
  return list;
}

[[nodiscard]] std::chrono::steady_clock::time_point
dns_deadline(const TransportTimeouts& timeouts,
             const std::chrono::steady_clock::time_point started) noexcept {
  constexpr auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::hours{24 * 365});
  auto bound = std::min(timeouts.connect, max_wait);
  if (timeouts.transfer && *timeouts.transfer < bound) {
    bound = *timeouts.transfer;
  }
  return started + bound;
}

// Curl starts both clocks when it takes over from our resolver. Deduct
// elapsed whole milliseconds so a positive remainder rounds up. Zero would
// silently disable a curl timeout, so fail an exhausted budget here.
[[nodiscard]] Result<TransportTimeouts>
remaining_timeouts(TransportTimeouts timeouts,
                   const std::chrono::steady_clock::time_point started) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  if (elapsed >= timeouts.connect ||
      (timeouts.transfer && elapsed >= *timeouts.transfer)) {
    return std::unexpected(
        make_error(ErrorCategory::network, "transfer timed out", true));
  }
  timeouts.connect -= elapsed;
  if (timeouts.transfer) {
    *timeouts.transfer -= elapsed;
  }
  return timeouts;
}

[[nodiscard]] Status configure_easy(CurlTransfer& transfer) {
  auto* const easy = transfer.easy.get();
  const auto& request = transfer.request;
  CURLcode code{CURLE_OK};
  auto set_opt = [&](const CURLoption option, const auto value) noexcept {
    if (code == CURLE_OK) {
      code = curl_easy_setopt(easy, option, value);
    }
  };
  set_opt(CURLOPT_URL, request.url.c_str());
  set_opt(CURLOPT_POST, 1L);
  set_opt(CURLOPT_POSTFIELDS, request.body.data());
  set_opt(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
  set_opt(CURLOPT_HTTPHEADER, transfer.headers.get());
  if (transfer.resolve_list) {
    set_opt(CURLOPT_RESOLVE, transfer.resolve_list.get());
  }
  set_opt(CURLOPT_NOSIGNAL, 1L);
  set_opt(CURLOPT_MAXFILESIZE_LARGE,
          static_cast<curl_off_t>(request.limits.max_response_bytes));
  set_opt(CURLOPT_WRITEFUNCTION, body_callback);
  set_opt(CURLOPT_WRITEDATA, &transfer);
  set_opt(CURLOPT_HEADERFUNCTION, header_callback);
  set_opt(CURLOPT_HEADERDATA, &transfer);
  auto remaining = remaining_timeouts(request.timeouts, transfer.started);
  if (!remaining) {
    return std::unexpected(std::move(remaining.error()));
  }
  set_opt(CURLOPT_CONNECTTIMEOUT_MS, saturated_milliseconds(remaining->connect));
  set_opt(CURLOPT_LOW_SPEED_LIMIT, 1L);
  set_opt(CURLOPT_LOW_SPEED_TIME, idle_timeout_seconds(request.timeouts.idle));
  set_opt(CURLOPT_SSL_VERIFYPEER, request.tls_verify_peer ? 1L : 0L);
  set_opt(CURLOPT_SSL_VERIFYHOST, request.tls_verify_peer ? 2L : 0L);
  // Leaving CURLOPT_TIMEOUT_MS unset keeps curl's default of no total bound,
  // which is what an unset transfer timeout means.
  if (remaining->transfer) {
    set_opt(CURLOPT_TIMEOUT_MS, saturated_milliseconds(*remaining->transfer));
  }
  // Same pattern for the optional network options: an empty value leaves
  // libcurl's default trust store and its proxy environment handling alone.
  if (!request.ca_bundle_path.empty()) {
    set_opt(CURLOPT_CAINFO, request.ca_bundle_path.c_str());
  }
  if (!request.proxy.empty()) {
    set_opt(CURLOPT_PROXY, request.proxy.c_str());
  }
  if (code != CURLE_OK) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "libcurl request setup failed"));
  }
#if CURL_AT_LEAST_VERSION(7, 87, 0)
  // getaddrinfo cannot be interrupted and can take many seconds without a network.
  // Direct HTTP(S) transfers pre-resolve through DnsResolver; this option remains
  // as a fallback for proxied transfers where libcurl still resolves the proxy host.
  static_cast<void>(curl_easy_setopt(easy, CURLOPT_QUICK_EXIT, 1L));
#endif
  return {};
}

[[nodiscard]] Result<TransportResult> finish_transfer(CurlTransfer& transfer,
                                                      const CURLcode code) {
  // A response can have no body, or a header callback can fail before the
  // first body chunk. Preserve its status on those paths too.
  if (transfer.status_code == 0) {
    transfer.status_code = read_response_code(transfer.easy.get()).value_or(0);
  }
  if (code != CURLE_OK) {
    auto error = curl_error::classify(static_cast<int>(code), transfer.callback_error);
    if (error.provider_request_id.empty()) {
      error.provider_request_id = transfer.provider_request_id;
    }
    // An in-stream provider error arrives on a 2xx response, so carry the
    // status it arrived on rather than reporting no HTTP response at all.
    if (error.http_status == 0 && transfer.status_code != 0) {
      error.http_status = static_cast<std::uint16_t>(transfer.status_code);
    }
    return std::unexpected(std::move(error));
  }
  if (transfer.status_code == 0) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "missing HTTP response status"));
  }
  if (transfer.status_code < 200 || transfer.status_code >= 300) {
    auto error = transport_policy::http_error(
        transfer.status_code, transfer.provider_request_id, transfer.error_body,
        transfer.request.provider_namespace);
    error.retry_after = read_retry_after(transfer.retry_after_values);
    return std::unexpected(std::move(error));
  }
  return TransportResult{
      .status_code = transfer.status_code,
      .provider_request_id = std::move(transfer.provider_request_id),
  };
}

[[nodiscard]] int
wait_milliseconds(const std::chrono::steady_clock::time_point deadline) noexcept {
  if (deadline == std::chrono::steady_clock::time_point::max()) {
    return static_cast<int>(longest_wait.count());
  }
  const auto now = std::chrono::steady_clock::now();
  if (deadline <= now) {
    return 0;
  }
  // Rounded up, so that a wait never ends just short of the deadline.
  const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
  return static_cast<int>(std::min(left, longest_wait).count());
}

} // namespace

namespace transport_policy {

bool header_name_equal(const std::string_view left,
                       const std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  return std::ranges::equal(left, right, [](const char lhs, const char rhs) {
    return std::tolower(static_cast<unsigned char>(lhs)) ==
           std::tolower(static_cast<unsigned char>(rhs));
  });
}

std::optional<std::size_t> parse_size(const std::string_view value) noexcept {
  std::size_t parsed{};
  const auto result =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
    return std::nullopt;
  }
  return parsed;
}

Status validate_timeouts(const TransportTimeouts& timeouts) {
  constexpr auto zero = std::chrono::milliseconds::zero();
  if (timeouts.connect <= zero || timeouts.idle <= zero ||
      (timeouts.transfer && *timeouts.transfer <= zero)) {
    return std::unexpected(make_error(
        ErrorCategory::invalid_config,
        "transport timeouts must be greater than 0 (transfer may be unset)"));
  }
  return {};
}

Status validate_request(const TransportRequest& request,
                        const BodyChunkSink& body_sink) {
  if (request.url.empty()) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_config, "transport URL is empty"));
  }
  if (!body_sink) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_state, "response sink is missing"));
  }
  return validate_timeouts(request.timeouts);
}

Status validate_headers(const std::vector<HttpHeader>& headers) {
  for (const auto& header : headers) {
    if (!valid_header_name(header.name) || !valid_header_value(header.value)) {
      return std::unexpected(
          make_error(ErrorCategory::protocol, "invalid request header"));
    }
  }
  return {};
}

void append_error_body(std::string& body, const std::string_view chunk) {
  if (body.size() < maximum_error_body_bytes) {
    body.append(chunk.substr(0, maximum_error_body_bytes - body.size()));
  }
}

Error http_error(const std::int32_t status, const std::string& request_id) {
  Error error;
  if (status == 401 || status == 403) {
    error = make_error(ErrorCategory::authentication, "provider authentication failed");
  } else if (status == 429) {
    error = make_error(ErrorCategory::rate_limit, "provider rate limit exceeded", true);
  } else if (status >= 500 && status <= 599) {
    error = make_error(ErrorCategory::network, "provider server error", true);
  } else {
    error = make_error(ErrorCategory::protocol, "provider rejected the request");
  }
  error.provider_request_id = request_id;
  error.http_status = static_cast<std::uint16_t>(status);
  return error;
}

// `body` and `provider_namespace` are the adjacent views transport.hpp declares.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
Error http_error(const std::int32_t status, const std::string& request_id,
                 const std::string_view body,
                 const std::string_view provider_namespace) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  auto error = http_error(status, request_id);
  if (body.empty()) {
    return error;
  }
  const auto document = schemacpp::JsonView::parse(body);
  if (document) {
    error.provider_detail = detail_from_document(*document, provider_namespace);
  }
  error.provider_message = body_message(body, document ? &*document : nullptr);
  return error;
}

std::string http_error_detail(const std::string_view body,
                              const std::string_view provider_namespace) {
  if (provider_namespace.empty() || body.empty()) {
    return {};
  }
  const auto document = schemacpp::JsonView::parse(body);
  return document ? detail_from_document(*document, provider_namespace) : std::string{};
}

std::string provider_message(const schemacpp::JsonView& payload) {
  const auto error = payload.find("error");
  for (const auto& candidate : {error ? error->find("message") : std::nullopt, error,
                                payload.find("message"), payload.find("detail")}) {
    if (const auto text = candidate ? candidate->string() : std::nullopt;
        text && !text->empty()) {
      return std::string{*text};
    }
  }
  return {};
}

bool valid_provider_token(const std::string_view token) noexcept {
  return !token.empty() && std::ranges::all_of(token, [](const char value) {
    return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
  });
}

std::string sanitize_provider_detail(const std::string_view detail) {
  constexpr std::size_t maximum_size = 128;
  const auto separator = detail.find(':');
  if (detail.size() > maximum_size || separator == std::string_view::npos ||
      !valid_provider_token(detail.substr(0, separator)) ||
      !valid_provider_token(detail.substr(separator + 1))) {
    return {};
  }
  return std::string{detail};
}

} // namespace transport_policy

namespace curl_error {

Error classify(const int code_value, const std::optional<Error>& callback_error) {
  if (callback_error) {
    return *callback_error;
  }
  const auto code = static_cast<CURLcode>(code_value);
  if (code == CURLE_FILESIZE_EXCEEDED) {
    return make_error(ErrorCategory::resource_limit,
                      "response exceeds configured limit");
  }
  if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CERTPROBLEM ||
      code == CURLE_SSL_CACERT_BADFILE || code == CURLE_SSL_ISSUER_ERROR) {
    return make_error(ErrorCategory::protocol, "TLS verification failed");
  }
  if (code == CURLE_WEIRD_SERVER_REPLY || code == CURLE_UNSUPPORTED_PROTOCOL ||
      code == CURLE_URL_MALFORMAT || code == CURLE_BAD_FUNCTION_ARGUMENT) {
    return make_error(ErrorCategory::protocol, "invalid server response");
  }
  // Curl reports the idle (low-speed) bound and the total bound with the same
  // code, so the message must not claim which one fired.
  if (code == CURLE_OPERATION_TIMEDOUT) {
    return make_error(ErrorCategory::network, "transfer timed out", true);
  }
  return make_error(ErrorCategory::network, "network transfer failed", true);
}

} // namespace curl_error

Status validate_curl_runtime_capabilities(const CurlRuntimeCapabilities capabilities) {
  if (capabilities.version_number < minimum_curl_version) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_config, "libcurl 7.84 or newer is required"));
  }
  if (!capabilities.thread_safe) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_config,
                   "libcurl must support thread-safe global initialization"));
  }
  if (!capabilities.asynchronous_dns) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_config,
                   "libcurl must provide asynchronous DNS resolution"));
  }
  return {};
}

Status curl_global_status() {
  static char cleanup_tag{};
  using GlobalCleanup =
      std::unique_ptr<char, decltype([](char*) noexcept { curl_global_cleanup(); })>;
  struct State {
    Status status{};
    GlobalCleanup cleanup{};
  };
  static const State state = [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      return State{
          .status = std::unexpected(make_error(ErrorCategory::network,
                                               "libcurl global initialization failed")),
      };
    }
    GlobalCleanup cleanup{&cleanup_tag};
    const auto* version = curl_version_info(CURLVERSION_NOW);
    const auto features =
        version == nullptr ? 0U : static_cast<unsigned int>(version->features);
    auto status = validate_curl_runtime_capabilities({
        .version_number = version == nullptr ? 0U : version->version_num,
        .thread_safe = (features & CURL_VERSION_THREADSAFE) != 0,
        .asynchronous_dns = (features & CURL_VERSION_ASYNCHDNS) != 0,
    });
    if (!status) {
      cleanup.reset();
    }
    return State{.status = std::move(status), .cleanup = std::move(cleanup)};
  }();
  return state.status;
}

// Single-flight, concurrency-bounded DNS lookup coordinator.
// Repeated cancellations against the same stalled host share a single in-flight
// lookup, and cancellations across distinct stalled hosts never exceed
// `max_concurrent` active resolver threads.
struct DnsResolver final {
  enum class PollState : std::uint8_t { pending, ready, failed };

  struct PollResult {
    PollState state{PollState::pending};
    std::vector<std::string> addresses{};
  };

  std::atomic<std::size_t> refs{1};
  HostLookup lookup_fn;
  std::size_t max_concurrent;
  std::size_t active_{};
  // Keep positive answers for libcurl's usual one minute, without extending
  // their lifetime on hits. Completed lookups never occupy resolver slots.
  static constexpr std::size_t cache_capacity = 64;
  std::mutex mutex_{};
  std::unordered_map<std::string, std::shared_ptr<DnsLookup>> lookups_{};
  std::vector<std::weak_ptr<MultiWake>> waiters_{};

  DnsResolver(HostLookup lookup, const std::size_t max_concurrent_lookups)
      : lookup_fn(std::move(lookup)),
        max_concurrent(std::max<std::size_t>(max_concurrent_lookups, 1)) {}

  [[nodiscard]] DnsResolverHandle retain() noexcept {
    refs.fetch_add(1, std::memory_order_relaxed);
    return DnsResolverHandle{this};
  }

  void release() noexcept {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  void register_waiter(const std::shared_ptr<MultiWake>& waiter) {
    if (!waiter) {
      return;
    }
    const std::scoped_lock lock{mutex_};
    std::erase_if(waiters_, [](const auto& existing) { return existing.expired(); });
    waiters_.push_back(waiter);
  }

  void unregister_waiter(const MultiWake* target) noexcept {
    const std::scoped_lock lock{mutex_};
    std::erase_if(waiters_, [target](const auto& existing) {
      const auto locked = existing.lock();
      return !locked || locked.get() == target;
    });
  }

  [[nodiscard]] std::shared_ptr<DnsLookup> find_lookup_locked(const std::string& host) {
    const auto found = lookups_.find(host);
    if (found == lookups_.end()) {
      return {};
    }
    if (found->second->expires <= std::chrono::steady_clock::now()) {
      lookups_.erase(found);
      return {};
    }
    return found->second;
  }

  void finish_lookup_locked(const std::string& host, DnsLookup& lookup) {
    --active_;
    lookup.done = true;
    if (lookup.addresses.empty()) {
      lookups_.erase(host);
      return;
    }
    lookup.expires = std::chrono::steady_clock::now() + std::chrono::minutes{1};
    if (lookups_.size() - active_ > cache_capacity) {
      // Pending entries have expiry max(), so they are never evicted.
      lookups_.erase(std::ranges::min_element(
          lookups_, {}, [](const auto& item) { return item.second->expires; }));
    }
  }

  [[nodiscard]] std::shared_ptr<DnsLookup>
  start_lookup_locked(const std::string& host) {
    auto lookup = std::make_shared<DnsLookup>();
    const auto [entry, inserted] = lookups_.emplace(host, lookup);
    if (!inserted) {
      return entry->second;
    }
    try {
      std::thread([self = retain(), host, lookup] mutable noexcept {
        std::vector<std::string> addresses;
        try {
          addresses = self->lookup_fn(host);
        } catch (...) {
          addresses.clear();
        }
        std::vector<std::shared_ptr<MultiWake>> to_wake;
        {
          const std::scoped_lock lock{self->mutex_};
          lookup->addresses = std::move(addresses);
          self->finish_lookup_locked(host, *lookup);
          // Release our handle under mutex_ so every read, write, and destruction
          // of DnsLookup is totally ordered by mutex_.
          lookup.reset();
          try {
            to_wake.reserve(self->waiters_.size());
            std::erase_if(self->waiters_, [&to_wake](const auto& weak) {
              if (auto locked = weak.lock()) {
                to_wake.push_back(std::move(locked));
                return false;
              }
              return true;
            });
          } catch (...) {
            to_wake.clear();
          }
        }
        for (const auto& waiter : to_wake) {
          waiter->wake();
        }
      }).detach();
      ++active_;
    } catch (...) {
      lookups_.erase(entry);
      return nullptr;
    }
    return lookup;
  }

  // Non-blockingly attaches `lookup` to an in-flight lookup for `host`, starting
  // one if a concurrency slot is available, and reports whether it has finished.
  [[nodiscard]] PollResult poll(const std::string& host,
                                std::shared_ptr<DnsLookup>& lookup) {
    const std::scoped_lock lock{mutex_};
    if (!lookup) {
      if (auto found = find_lookup_locked(host)) {
        lookup = std::move(found);
      } else if (active_ < max_concurrent) {
        lookup = start_lookup_locked(host);
        if (!lookup) {
          return {.state = PollState::failed};
        }
      } else {
        return {.state = PollState::pending};
      }
    }
    if (!lookup->done) {
      return {.state = PollState::pending};
    }
    auto addresses = lookup->addresses;
    lookup.reset();
    if (addresses.empty()) {
      return {.state = PollState::failed};
    }
    return {.state = PollState::ready, .addresses = std::move(addresses)};
  }
};

void DnsResolverDeleter::operator()(DnsResolver* resolver) const noexcept {
  if (resolver != nullptr) {
    resolver->release();
  }
}

namespace {

[[nodiscard]] DnsResolverHandle default_dns_resolver() {
  // Immortal (initial refcount 1 is never released) so a detached getaddrinfo
  // thread returning during static teardown never touches a destroyed mutex.
  static auto* const instance =
      new DnsResolver(system_host_lookup, default_max_concurrent_dns_lookups);
  return instance->retain();
}

} // namespace

CurlTransport::CurlTransport() : CurlTransport(default_dns_resolver()) {}

CurlTransport::CurlTransport(HostLookup lookup,
                             const std::size_t max_concurrent_lookups)
    : CurlTransport(DnsResolverHandle{
          new DnsResolver(lookup ? std::move(lookup) : HostLookup{system_host_lookup},
                          max_concurrent_lookups)}) {}

CurlTransport::CurlTransport(DnsResolverHandle resolver)
    : multi_(curl_global_status() ? curl_multi_init() : nullptr),
      wake_handle_(multi_ != nullptr ? std::make_shared<MultiWake>(multi_) : nullptr),
      resolver_(std::move(resolver)) {
  if (multi_ != nullptr) {
#if CURL_AT_LEAST_VERSION(8, 20, 0)
    // Resolver threads belong to the multi handle from this version on, so its cleanup
    // needs the same permission not to wait for them that each transfer has.
    static_cast<void>(curl_multi_setopt(multi_, CURLMOPT_QUICK_EXIT, 1L));
#endif
    if (resolver_) {
      resolver_->register_waiter(wake_handle_);
    }
  }
}

CurlTransport::~CurlTransport() {
  if (wake_handle_) {
    wake_handle_->detach();
  }
  if (resolver_) {
    resolver_->unregister_waiter(wake_handle_.get());
  }
  transfers_.clear();
  if (multi_ != nullptr) {
    static_cast<void>(curl_multi_cleanup(multi_));
  }
}

Status CurlTransport::status() const {
  if (auto status = curl_global_status(); !status) {
    return status;
  }
  // Every command reaches the worker through a wake, and libcurl creates the handle
  // even when it could not open the pipe that carries one. A spare wake does no harm.
  if (multi_ == nullptr || curl_multi_wakeup(multi_) != CURLM_OK) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl multi handle creation failed"));
  }
  return {};
}

Status CurlTransport::attach_to_multi(CurlTransfer& transfer) {
  transfer.easy.reset(curl_easy_init());
  if (!transfer.easy) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl request initialization failed"));
  }
  if (auto status = configure_easy(transfer); !status) {
    return status;
  }
  if (curl_multi_add_handle(multi_, transfer.easy.get()) != CURLM_OK) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl transfer setup failed", true));
  }
  transfer.multi = multi_;
  return {};
}

void CurlTransport::advance_pending_dns(
    std::vector<FinishedTransfer>& finished,
    std::chrono::steady_clock::time_point& earliest_deadline) {
  for (auto it = transfers_.begin(); it != transfers_.end();) {
    auto& transfer = **it;
    if (!transfer.dns) {
      ++it;
      continue;
    }
    if (std::chrono::steady_clock::now() >= transfer.dns->deadline) {
      finished.push_back({
          .turn_id = transfer.turn_id,
          .result = std::unexpected(
              make_error(ErrorCategory::network, "transfer timed out", true)),
      });
      it = transfers_.erase(it);
      continue;
    }
    const auto polled =
        resolver_->poll(transfer.dns->target.host, transfer.dns->lookup);
    if (polled.state == DnsResolver::PollState::pending) {
      earliest_deadline = std::min(earliest_deadline, transfer.dns->deadline);
      ++it;
      continue;
    }
    if (polled.state == DnsResolver::PollState::failed) {
      finished.push_back({
          .turn_id = transfer.turn_id,
          .result = std::unexpected(
              make_error(ErrorCategory::network, "network transfer failed", true)),
      });
      it = transfers_.erase(it);
      continue;
    }
    auto resolve_list = build_resolve_list(transfer.dns->target, polled.addresses);
    transfer.dns.reset();
    if (!resolve_list) {
      finished.push_back({
          .turn_id = transfer.turn_id,
          .result = std::unexpected(std::move(resolve_list.error())),
      });
      it = transfers_.erase(it);
      continue;
    }
    transfer.resolve_list = std::move(*resolve_list);
    if (auto status = attach_to_multi(transfer); !status) {
      finished.push_back({
          .turn_id = transfer.turn_id,
          .result = std::unexpected(std::move(status.error())),
      });
      it = transfers_.erase(it);
      continue;
    }
    ++it;
  }
}

void CurlTransport::fail_all_transfers(std::vector<FinishedTransfer>& finished) {
  for (const auto& transfer : transfers_) {
    auto error =
        make_error(ErrorCategory::network, "libcurl transfer driver failed", true);
    error.provider_request_id = transfer->provider_request_id;
    finished.push_back({transfer->turn_id, std::unexpected(std::move(error))});
  }
  transfers_.clear();
}

Status CurlTransport::start(const TurnId turn_id, TransportRequest request,
                            BodyChunkSink body_sink) {
  assert(std::ranges::none_of(transfers_, [turn_id](const auto& existing) {
    return existing->turn_id == turn_id;
  }));
  if (auto status = transport_policy::validate_request(request, body_sink); !status) {
    return status;
  }
  if (multi_ == nullptr) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl multi handle creation failed"));
  }
  auto headers = build_headers(request.headers);
  if (!headers) {
    return std::unexpected(std::move(headers.error()));
  }
  auto transfer = std::make_unique<CurlTransfer>();
  transfer->turn_id = turn_id;
  transfer->request = std::move(request);
  transfer->body_sink = std::move(body_sink);
  transfer->headers = std::move(*headers);
  if (auto target = extract_resolve_target(transfer->request)) {
    PendingDns pending{
        .target = std::move(*target),
        .deadline = dns_deadline(transfer->request.timeouts, transfer->started),
    };
    const auto polled = resolver_->poll(pending.target.host, pending.lookup);
    if (polled.state == DnsResolver::PollState::failed) {
      return std::unexpected(
          make_error(ErrorCategory::network, "network transfer failed", true));
    }
    if (polled.state == DnsResolver::PollState::ready) {
      auto resolve_list = build_resolve_list(pending.target, polled.addresses);
      if (!resolve_list) {
        return std::unexpected(std::move(resolve_list.error()));
      }
      transfer->resolve_list = std::move(*resolve_list);
      if (auto status = attach_to_multi(*transfer); !status) {
        return status;
      }
    } else {
      transfer->dns = std::move(pending);
    }
  } else {
    if (auto status = attach_to_multi(*transfer); !status) {
      return status;
    }
  }
  transfers_.push_back(std::move(transfer));
  return {};
}

void CurlTransport::cancel(const TurnId turn_id) noexcept {
  std::erase_if(transfers_, [turn_id](const auto& transfer) {
    return transfer->turn_id == turn_id;
  });
}

std::size_t CurlTransport::in_flight() const noexcept { return transfers_.size(); }

std::vector<FinishedTransfer>
CurlTransport::poll(const std::chrono::steady_clock::time_point deadline) {
  std::vector<FinishedTransfer> finished;
  auto effective_deadline = deadline;
  advance_pending_dns(finished, effective_deadline);

  const bool has_multi_transfers = std::ranges::any_of(
      transfers_, [](const auto& transfer) { return transfer->multi != nullptr; });
  if (has_multi_transfers) {
    int count = 0;
    if (curl_multi_perform(multi_, &count) != CURLM_OK) {
      fail_all_transfers(finished);
      return finished;
    }
    while (const auto* message = curl_multi_info_read(multi_, &count)) {
      const auto ended =
          std::ranges::find(transfers_, message->easy_handle,
                            [](const auto& transfer) { return transfer->easy.get(); });
      if (message->msg != CURLMSG_DONE || ended == transfers_.end()) {
        continue;
      }
      finished.push_back({
          .turn_id = (*ended)->turn_id,
          .result = finish_transfer(**ended, message->data.result),
      });
      // Last, because libcurl frees the message with the transfer.
      transfers_.erase(ended);
    }
  }

  if (!finished.empty()) {
    return finished;
  }

  if (curl_multi_poll(multi_, nullptr, 0, wait_milliseconds(effective_deadline),
                      nullptr) != CURLM_OK) {
    if (transfers_.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
      return {};
    }
    fail_all_transfers(finished);
    return finished;
  }
  return {};
}

void CurlTransport::wake() noexcept {
  if (multi_ != nullptr) {
    static_cast<void>(curl_multi_wakeup(multi_));
  }
}

} // namespace harnesscpp::detail
