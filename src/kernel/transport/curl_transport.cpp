#include "kernel/kernel.hpp"

#include "kernel/transport/curl_transport.hpp"

#include "kernel/error.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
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
// connect and idle bounds always keep armed.
constexpr int poll_ceiling_ms = 60'000;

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

struct EasyLists {
  curl_slist* headers{};
  curl_slist* resolve{};
};

struct ResolveTarget {
  std::string host{};
  std::string port{};
};

// Detaches an added easy handle at scope exit, which returns its connection to
// the multi handle's cache for the next transfer. It must be destroyed before the
// easy handle it names.
struct MultiDetach {
  CURLM* multi;
  CURL* easy;

  ~MultiDetach() { static_cast<void>(curl_multi_remove_handle(multi, easy)); }
};

struct TransferContext {
  CURL* easy{};
  std::chrono::steady_clock::time_point started{};
  std::stop_token shutdown{};
  const std::atomic<bool>* cancelled{};
  BodyChunkSink* body_sink{};
  std::size_t limit{};
  std::size_t received_bytes{};
  std::int32_t status_code{};
  std::string provider_request_id{};
  std::vector<std::string> retry_after_values{};
  std::optional<Error> callback_error{};
  // Bounded prefix of a non-2xx body, retained only long enough to extract the
  // provider's error token and message. Never delivered to the sink.
  std::string error_body{};
  curl_error::AbortCause abort_cause{curl_error::AbortCause::none};
};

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
[[nodiscard]] Status account_bytes(TransferContext& context, const std::size_t bytes) {
  if (context.received_bytes > context.limit ||
      bytes > context.limit - context.received_bytes) {
    return std::unexpected(
        make_error(ErrorCategory::resource_limit, "response exceeds configured limit"));
  }
  context.received_bytes += bytes;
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
// the context and reported to libcurl as a short write, which aborts the
// transfer; no exception crosses back into C.
template <typename Accept>
[[nodiscard]] std::size_t guarded_callback(void* userdata, const std::string_view data,
                                           const char* exception_message,
                                           Accept accept) noexcept {
  auto& context = *static_cast<TransferContext*>(userdata);
  try {
    auto status = accept(context, data);
    if (!status) {
      context.callback_error = std::move(status.error());
      return 0;
    }
    return data.size();
  } catch (...) {
    context.callback_error = make_error(ErrorCategory::protocol, exception_message);
    return 0;
  }
}

[[nodiscard]] Status accept_header(TransferContext& context,
                                   const std::string_view line) {
  if (auto status = account_bytes(context, line.size()); !status) {
    return status;
  }
  const auto field = trim(line);
  if (field.empty()) {
    return {};
  }
  // Libcurl reports status lines, fields and trailers in wire order. Reset only
  // response metadata, never the combined byte count, at each status line.
  if (field.starts_with("HTTP/")) {
    context.status_code = 0;
    context.provider_request_id.clear();
    context.retry_after_values.clear();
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
    if (*length > context.limit) {
      return std::unexpected(make_error(ErrorCategory::resource_limit,
                                        "response exceeds configured limit"));
    }
  } else if (transport_policy::header_name_equal(name, "retry-after")) {
    context.retry_after_values.emplace_back(value);
  } else if (transport_policy::header_name_equal(name, "request-id") ||
             transport_policy::header_name_equal(name, "x-request-id") ||
             transport_policy::header_name_equal(name, "anthropic-request-id")) {
    if (value.size() > maximum_request_id_bytes) {
      return std::unexpected(make_error(ErrorCategory::protocol,
                                        "provider request identifier is too large"));
    }
    context.provider_request_id = value;
  }
  return {};
}

[[nodiscard]] Status accept_body(TransferContext& context,
                                 const std::string_view chunk) {
  if (context.status_code == 0) {
    const auto code = read_response_code(context.easy);
    if (!code) {
      return std::unexpected(
          make_error(ErrorCategory::protocol, "missing HTTP response status"));
    }
    context.status_code = *code;
  }
  if (auto status = account_bytes(context, chunk.size()); !status) {
    return status;
  }
  if (context.status_code < 200 || context.status_code >= 300) {
    transport_policy::append_error_body(context.error_body, chunk);
    return {};
  }
  auto status = (*context.body_sink)(chunk);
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

// Records why the transfer is being abandoned, so that finish_transfer reports the
// right kind of cancellation.
[[nodiscard]] bool cancellation_requested(TransferContext& context) noexcept {
  if (context.shutdown.stop_requested()) {
    context.abort_cause = curl_error::AbortCause::harness_shutdown;
    return true;
  }
  if (context.cancelled->load(std::memory_order_acquire)) {
    context.abort_cause = curl_error::AbortCause::turn_cancelled;
    return true;
  }
  return false;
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

[[nodiscard]] std::optional<Error>
cancellation_error(const std::stop_token& shutdown,
                   const std::atomic<bool>& cancelled) {
  if (shutdown.stop_requested()) {
    return curl_error::cancelled(curl_error::AbortCause::harness_shutdown);
  }
  if (cancelled.load(std::memory_order_acquire)) {
    return curl_error::cancelled(curl_error::AbortCause::turn_cancelled);
  }
  return std::nullopt;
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

[[nodiscard]] Status configure_easy(CURL* easy, const TransportRequest& request,
                                    const EasyLists lists, TransferContext& context) {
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
  set_opt(CURLOPT_HTTPHEADER, lists.headers);
  if (lists.resolve != nullptr) {
    set_opt(CURLOPT_RESOLVE, lists.resolve);
  }
  set_opt(CURLOPT_NOSIGNAL, 1L);
  set_opt(CURLOPT_MAXFILESIZE_LARGE,
          static_cast<curl_off_t>(request.limits.max_response_bytes));
  set_opt(CURLOPT_WRITEFUNCTION, body_callback);
  set_opt(CURLOPT_WRITEDATA, &context);
  set_opt(CURLOPT_HEADERFUNCTION, header_callback);
  set_opt(CURLOPT_HEADERDATA, &context);
  auto remaining = remaining_timeouts(request.timeouts, context.started);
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

[[nodiscard]] Status validate_execution(Status startup_status,
                                        const std::stop_token& shutdown,
                                        const std::atomic<bool>& cancelled) {
  if (!startup_status) {
    return std::unexpected(std::move(startup_status.error()));
  }
  if (auto aborted = cancellation_error(shutdown, cancelled)) {
    return std::unexpected(std::move(*aborted));
  }
  return {};
}

[[nodiscard]] Result<CURLcode> drive_transfer(CURLM* multi, TransferContext& context) {
  int running = 0;
  while (true) {
    if (cancellation_requested(context)) {
      return CURLE_ABORTED_BY_CALLBACK;
    }
    if (curl_multi_perform(multi, &running) != CURLM_OK) {
      return std::unexpected(
          make_error(ErrorCategory::network, "libcurl transfer driver failed", true));
    }
    if (running == 0) {
      break;
    }
    int ready = 0;
    if (curl_multi_poll(multi, nullptr, 0, poll_ceiling_ms, &ready) != CURLM_OK) {
      return std::unexpected(
          make_error(ErrorCategory::network, "libcurl transfer wait failed", true));
    }
  }

  int messages_remaining = 0;
  while (auto* message = curl_multi_info_read(multi, &messages_remaining)) {
    if (message->msg == CURLMSG_DONE) {
      return message->data.result;
    }
  }
  return std::unexpected(
      make_error(ErrorCategory::protocol, "libcurl transfer result is missing"));
}

[[nodiscard]] Result<TransportResult> finish_transfer(CURL* easy, const CURLcode code,
                                                      TransferContext& context,
                                                      const TransportRequest& request) {
  // A response can have no body, or a header callback can fail before the
  // first body chunk. Preserve its status on those paths too.
  if (context.status_code == 0) {
    context.status_code = read_response_code(easy).value_or(0);
  }
  if (code != CURLE_OK) {
    auto error = curl_error::classify(static_cast<int>(code), context.callback_error,
                                      context.abort_cause);
    if (error.provider_request_id.empty()) {
      error.provider_request_id = context.provider_request_id;
    }
    // An in-stream provider error arrives on a 2xx response, so carry the
    // status it arrived on rather than reporting no HTTP response at all.
    if (error.http_status == 0 && context.status_code != 0) {
      error.http_status = static_cast<std::uint16_t>(context.status_code);
    }
    return std::unexpected(std::move(error));
  }
  if (context.status_code == 0) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "missing HTTP response status"));
  }
  if (context.status_code < 200 || context.status_code >= 300) {
    auto error =
        transport_policy::http_error(context.status_code, context.provider_request_id,
                                     context.error_body, request.provider_namespace);
    error.retry_after = read_retry_after(context.retry_after_values);
    return std::unexpected(std::move(error));
  }
  return TransportResult{
      .status_code = context.status_code,
      .provider_request_id = std::move(context.provider_request_id),
  };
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

Error cancelled(const AbortCause cause) {
  const auto message = cause == AbortCause::harness_shutdown
                           ? "transfer cancelled by harness shutdown"
                           : "transfer cancelled";
  return make_error(ErrorCategory::cancelled, message);
}

Error classify(const int code_value, const std::optional<Error>& callback_error,
               const AbortCause abort_cause) {
  if (callback_error) {
    return *callback_error;
  }
  if (abort_cause != AbortCause::none) {
    return cancelled(abort_cause);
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
  struct InFlightLookup {
    std::vector<std::string> addresses{};
    std::chrono::steady_clock::time_point expires{
        std::chrono::steady_clock::time_point::max()};
    bool done{false};
  };

  std::atomic<std::size_t> refs{1};
  HostLookup lookup_fn;
  std::size_t max_concurrent;
  std::size_t active_{};
  // Keep positive answers for libcurl's usual one minute, without extending
  // their lifetime on hits. Completed lookups never occupy resolver slots.
  static constexpr std::size_t cache_capacity = 64;
  std::mutex mutex_{};
  std::condition_variable_any cv_{};
  std::unordered_map<std::string, std::shared_ptr<InFlightLookup>> lookups_{};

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

  void wake() noexcept {
    {
      const std::scoped_lock lock{mutex_};
    }
    cv_.notify_all();
  }

  [[nodiscard]] std::shared_ptr<InFlightLookup>
  find_lookup_locked(const std::string& host) {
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

  void finish_lookup_locked(const std::string& host, InFlightLookup& lookup) {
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

  [[nodiscard]] std::shared_ptr<InFlightLookup>
  start_lookup_locked(const std::string& host) {
    auto lookup = std::make_shared<InFlightLookup>();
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
        {
          const std::scoped_lock lock{self->mutex_};
          lookup->addresses = std::move(addresses);
          self->finish_lookup_locked(host, *lookup);
          // Release our handle under mutex_ so every read, write, and destruction
          // of InFlightLookup is totally ordered by mutex_.
          lookup.reset();
        }
        self->cv_.notify_all();
      }).detach();
      ++active_;
    } catch (...) {
      lookups_.erase(entry);
      return nullptr;
    }
    return lookup;
  }

  [[nodiscard]] Result<std::shared_ptr<InFlightLookup>>
  acquire_lookup(std::unique_lock<std::mutex>& lock, const std::string& host,
                 const std::chrono::steady_clock::time_point deadline,
                 const std::stop_token& shutdown, const std::atomic<bool>& cancelled) {
    while (true) {
      if (auto aborted = cancellation_error(shutdown, cancelled)) {
        return std::unexpected(std::move(*aborted));
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return std::unexpected(
            make_error(ErrorCategory::network, "transfer timed out", true));
      }
      if (auto found = find_lookup_locked(host)) {
        return found;
      }
      if (active_ < max_concurrent) {
        auto lookup = start_lookup_locked(host);
        if (!lookup) {
          return std::unexpected(
              make_error(ErrorCategory::network, "network transfer failed", true));
        }
        return lookup;
      }
      static_cast<void>(cv_.wait_until(lock, shutdown, deadline, [&] {
        return cancelled.load(std::memory_order_acquire) || lookups_.contains(host) ||
               active_ < max_concurrent;
      }));
    }
  }

  [[nodiscard]] Result<std::vector<std::string>>
  resolve(const std::string& host, const std::chrono::steady_clock::time_point deadline,
          const std::stop_token& shutdown, const std::atomic<bool>& cancelled) {
    std::vector<std::string> addresses;
    {
      std::unique_lock lock{mutex_};
      auto acquired = acquire_lookup(lock, host, deadline, shutdown, cancelled);
      if (!acquired) {
        return std::unexpected(std::move(acquired.error()));
      }
      // Destroyed before `lock` releases mutex_.
      const auto lookup = std::move(*acquired);
      while (!lookup->done) {
        if (auto aborted = cancellation_error(shutdown, cancelled)) {
          return std::unexpected(std::move(*aborted));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          return std::unexpected(
              make_error(ErrorCategory::network, "transfer timed out", true));
        }
        static_cast<void>(cv_.wait_until(lock, shutdown, deadline, [&] {
          return lookup->done || cancelled.load(std::memory_order_acquire);
        }));
      }
      if (auto aborted = cancellation_error(shutdown, cancelled)) {
        return std::unexpected(std::move(*aborted));
      }
      addresses = lookup->addresses;
    }
    if (addresses.empty()) {
      return std::unexpected(
          make_error(ErrorCategory::network, "network transfer failed", true));
    }
    return addresses;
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
  // thread returning during static teardown never touches a destroyed mutex or cv.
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
      resolver_(std::move(resolver)) {
#if CURL_AT_LEAST_VERSION(8, 20, 0)
  // Resolver threads belong to the multi handle from this version on, so its cleanup
  // needs the same permission not to wait for them that each transfer has.
  if (multi_ != nullptr) {
    static_cast<void>(curl_multi_setopt(multi_, CURLMOPT_QUICK_EXIT, 1L));
  }
#endif
}

CurlTransport::~CurlTransport() {
  if (multi_ != nullptr) {
    static_cast<void>(curl_multi_cleanup(multi_));
  }
}

// Reports a failed construction before any transfer is attempted.
Status CurlTransport::status() const {
  if (auto status = curl_global_status(); !status) {
    return status;
  }
  if (multi_ == nullptr) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl multi handle creation failed"));
  }
  return {};
}

void CurlTransport::wake() noexcept {
  if (resolver_) {
    resolver_->wake();
  }
  if (multi_ != nullptr) {
    static_cast<void>(curl_multi_wakeup(multi_));
  }
}

Result<TransportResult> CurlTransport::perform(const TransportRequest& request,
                                               const std::stop_token shutdown,
                                               const std::atomic<bool>& cancelled,
                                               BodyChunkSink& body_sink) {
  if (auto status = validate_execution(this->status(), shutdown, cancelled); !status) {
    return std::unexpected(std::move(status.error()));
  }
  if (auto status = transport_policy::validate_request(request, body_sink); !status) {
    return std::unexpected(std::move(status.error()));
  }
  auto headers = build_headers(request.headers);
  if (!headers) {
    return std::unexpected(std::move(headers.error()));
  }
  const auto started = std::chrono::steady_clock::now();
  HeaderList resolve_list;
  if (const auto target = extract_resolve_target(request)) {
    auto addresses = resolver_->resolve(
        target->host, dns_deadline(request.timeouts, started), shutdown, cancelled);
    if (!addresses) {
      return std::unexpected(std::move(addresses.error()));
    }
    auto built = build_resolve_list(*target, *addresses);
    if (!built) {
      return std::unexpected(std::move(built.error()));
    }
    resolve_list = std::move(*built);
  }
  EasyHandle easy{curl_easy_init()};
  if (!easy) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl request initialization failed"));
  }
  TransferContext context{
      .easy = easy.get(),
      .started = started,
      .shutdown = shutdown,
      .cancelled = &cancelled,
      .body_sink = &body_sink,
      .limit = request.limits.max_response_bytes,
  };
  if (auto status = configure_easy(
          easy.get(), request,
          {.headers = headers->get(), .resolve = resolve_list.get()}, context);
      !status) {
    return std::unexpected(std::move(status.error()));
  }
  if (curl_multi_add_handle(multi_, easy.get()) != CURLM_OK) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl transfer setup failed", true));
  }
  const MultiDetach detach{.multi = multi_, .easy = easy.get()};
  auto code = drive_transfer(multi_, context);
  if (!code) {
    code.error().provider_request_id = context.provider_request_id;
    return std::unexpected(std::move(code.error()));
  }
  return finish_transfer(easy.get(), *code, context, request);
}

} // namespace harnesscpp::detail
