#include "kernel/kernel.hpp"

#include "http.hpp"

#include "kernel/error.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

constexpr auto minimum_curl_version = CURL_VERSION_BITS(7, 84, 0);
constexpr std::size_t maximum_request_id_bytes = 256;

struct EasyDeleter {
  void operator()(CURL* easy) const noexcept { curl_easy_cleanup(easy); }
};

using EasyHandle = std::unique_ptr<CURL, EasyDeleter>;

struct HeaderListDeleter {
  void operator()(curl_slist* list) const noexcept { curl_slist_free_all(list); }
};

using HeaderList = std::unique_ptr<curl_slist, HeaderListDeleter>;

struct BlockingTransfer {
  const TransportRequest& request;
  const BodyChunkSink& body_sink;
  CURL* easy{};
  std::size_t received_bytes{};
  std::int32_t status_code{};
  std::string provider_request_id{};
  std::optional<Error> callback_error{};
  std::string error_body{};
};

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

[[nodiscard]] Status account_bytes(BlockingTransfer& transfer,
                                   const std::size_t bytes) {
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

// Runs one libcurl callback and contains every C++ exception before returning to C.
template <typename Accept>
[[nodiscard]] std::size_t guarded_callback(void* userdata, const std::string_view data,
                                           const char* exception_message,
                                           Accept accept) noexcept {
  if (data.empty()) {
    return 0;
  }
  auto& transfer = *static_cast<BlockingTransfer*>(userdata);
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

[[nodiscard]] Status accept_header(BlockingTransfer& transfer,
                                   const std::string_view line) {
  if (auto status = account_bytes(transfer, line.size()); !status) {
    return status;
  }
  const auto field = trim(line);
  if (field.empty()) {
    return {};
  }
  if (field.starts_with("HTTP/")) {
    transfer.status_code = 0;
    transfer.provider_request_id.clear();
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

[[nodiscard]] Status accept_body(BlockingTransfer& transfer,
                                 const std::string_view chunk) {
  if (transfer.status_code == 0) {
    const auto code = read_response_code(transfer.easy);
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

[[nodiscard]] long
saturated_milliseconds(const std::chrono::milliseconds value) noexcept {
  using Rep = std::chrono::milliseconds::rep;
  return static_cast<long>(
      std::min<Rep>(value.count(), static_cast<Rep>(std::numeric_limits<long>::max())));
}

[[nodiscard]] long
idle_timeout_seconds(const std::chrono::milliseconds value) noexcept {
  using Rep = std::chrono::seconds::rep;
  const auto seconds = std::chrono::ceil<std::chrono::seconds>(value).count();
  return std::max(1L,
                  static_cast<long>(std::min<Rep>(
                      seconds, static_cast<Rep>(std::numeric_limits<long>::max()))));
}

[[nodiscard]] Error classify_curl_error(const CURLcode code,
                                        const std::optional<Error>& callback_error) {
  if (callback_error) {
    return *callback_error;
  }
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
  if (code == CURLE_OPERATION_TIMEDOUT) {
    return make_error(ErrorCategory::network, "transfer timed out", true);
  }
  return make_error(ErrorCategory::network, "network transfer failed", true);
}

} // namespace

Status init_http_client() {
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
    if (version == nullptr || version->version_num < minimum_curl_version) {
      cleanup.reset();
      return State{
          .status = std::unexpected(make_error(ErrorCategory::invalid_config,
                                               "libcurl 7.84 or newer is required")),
      };
    }
    if ((features & CURL_VERSION_THREADSAFE) == 0U) {
      cleanup.reset();
      return State{
          .status = std::unexpected(
              make_error(ErrorCategory::invalid_config,
                         "libcurl must support thread-safe global initialization")),
      };
    }
    return State{.status = {}, .cleanup = std::move(cleanup)};
  }();
  return state.status;
}

Result<TransportResult> http_post(const TransportRequest& request,
                                  const BodyChunkSink& body_sink) {
  if (auto init = init_http_client(); !init) {
    return std::unexpected(std::move(init.error()));
  }
  if (auto valid = transport_policy::validate_request(request, body_sink); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto headers = build_headers(request.headers);
  if (!headers) {
    return std::unexpected(std::move(headers.error()));
  }
  const EasyHandle easy{curl_easy_init()};
  if (!easy) {
    return std::unexpected(
        make_error(ErrorCategory::network, "libcurl request initialization failed"));
  }

  BlockingTransfer transfer{
      .request = request,
      .body_sink = body_sink,
      .easy = easy.get(),
  };

  CURLcode setup{CURLE_OK};
  auto set_opt = [&](const CURLoption option, const auto value) noexcept {
    if (setup == CURLE_OK) {
      setup = curl_easy_setopt(easy.get(), option, value);
    }
  };
  set_opt(CURLOPT_URL, request.url.c_str());
  set_opt(CURLOPT_POST, 1L);
  set_opt(CURLOPT_POSTFIELDS, request.body.data());
  set_opt(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
  set_opt(CURLOPT_HTTPHEADER, headers->get());
  set_opt(CURLOPT_NOSIGNAL, 1L);
  set_opt(CURLOPT_MAXFILESIZE_LARGE,
          static_cast<curl_off_t>(request.limits.max_response_bytes));
  set_opt(CURLOPT_WRITEFUNCTION, body_callback);
  set_opt(CURLOPT_WRITEDATA, &transfer);
  set_opt(CURLOPT_HEADERFUNCTION, header_callback);
  set_opt(CURLOPT_HEADERDATA, &transfer);
  set_opt(CURLOPT_CONNECTTIMEOUT_MS, saturated_milliseconds(request.timeouts.connect));
  set_opt(CURLOPT_LOW_SPEED_LIMIT, 1L);
  set_opt(CURLOPT_LOW_SPEED_TIME, idle_timeout_seconds(request.timeouts.idle));
  set_opt(CURLOPT_SSL_VERIFYPEER, request.tls_verify_peer ? 1L : 0L);
  set_opt(CURLOPT_SSL_VERIFYHOST, request.tls_verify_peer ? 2L : 0L);
  if (request.timeouts.transfer) {
    set_opt(CURLOPT_TIMEOUT_MS, saturated_milliseconds(*request.timeouts.transfer));
  }
  if (!request.ca_bundle_path.empty()) {
    set_opt(CURLOPT_CAINFO, request.ca_bundle_path.c_str());
  }
  if (!request.proxy.empty()) {
    set_opt(CURLOPT_PROXY, request.proxy.c_str());
  }
  if (setup != CURLE_OK) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "libcurl request setup failed"));
  }

  const CURLcode result = curl_easy_perform(easy.get());
  if (transfer.status_code == 0) {
    transfer.status_code = read_response_code(easy.get()).value_or(0);
  }
  if (result != CURLE_OK) {
    auto error = classify_curl_error(result, transfer.callback_error);
    if (error.provider_request_id.empty()) {
      error.provider_request_id = transfer.provider_request_id;
    }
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
    return std::unexpected(
        transport_policy::http_error(transfer.status_code, transfer.provider_request_id,
                                     transfer.error_body, request.provider_namespace));
  }
  return TransportResult{
      .status_code = transfer.status_code,
      .provider_request_id = std::move(transfer.provider_request_id),
  };
}

} // namespace harnesscpp::detail
