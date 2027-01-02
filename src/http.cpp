#include "http.hpp"

#include "error.hpp"
#include "kernel.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <curl/curl.h>
#include <limits>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

constexpr auto minimum_curl_version = CURL_VERSION_BITS(7, 84, 0);

struct EasyDeleter {
  void operator()(CURL* easy) const noexcept { curl_easy_cleanup(easy); }
};

using EasyHandle = std::unique_ptr<CURL, EasyDeleter>;

struct HeaderListDeleter {
  void operator()(curl_slist* list) const noexcept { curl_slist_free_all(list); }
};

using HeaderList = std::unique_ptr<curl_slist, HeaderListDeleter>;

struct BlockingTransfer {
  const HttpRequest& request;
  const BodyChunkSink& body_sink;
  CURL* easy{};
  std::size_t received_bytes{};
  std::int32_t status_code{};
  std::string provider_request_id{};
  std::optional<Error> callback_error{};
  std::string error_body{};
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

// RFC 9110 field-value: printable ASCII, horizontal tab, and obs-text (0x80-0xFF).
// Rejecting NUL and other controls prevents curl_slist_append C-string truncation.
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

[[nodiscard]] std::string_view
error_token(const schemacpp::JsonView& document) noexcept {
  const auto error = document.find("error");
  if (!error) {
    return {};
  }
  for (const auto* name : {"type", "code"}) {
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
  return http_policy::sanitize_provider_detail(std::string{provider_namespace} + ":" +
                                               std::string{token});
}

[[nodiscard]] std::string body_message(const std::string_view body,
                                       const schemacpp::JsonView* document) {
  if (document != nullptr) {
    return http_policy::provider_message(*document);
  }
  const auto trimmed = trim(body);
  if (trimmed.empty() || trimmed.starts_with('<') || trimmed.starts_with('{') ||
      trimmed.starts_with('[')) {
    return {};
  }
  return std::string{body};
}

[[nodiscard]] Status account_bytes(BlockingTransfer& transfer,
                                   const std::size_t bytes) {
  const auto limit = transfer.request.max_response_bytes;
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
  if (http_policy::header_name_equal(name, "content-length")) {
    const auto length = http_policy::parse_size(value);
    if (!length) {
      return std::unexpected(
          make_error(ErrorCategory::protocol, "invalid response length"));
    }
    if (*length > transfer.request.max_response_bytes) {
      return std::unexpected(make_error(ErrorCategory::resource_limit,
                                        "response exceeds configured limit"));
    }
  } else if (http_policy::header_name_equal(name, "request-id") ||
             http_policy::header_name_equal(name, "x-request-id") ||
             http_policy::header_name_equal(name, "anthropic-request-id")) {
    transfer.provider_request_id = sanitize_request_id(value);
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
    http_policy::append_error_body(transfer.error_body, chunk);
    return {};
  }
  auto status = transfer.body_sink(chunk);
  if (!status) {
    auto error = std::move(status.error());
    if (error.message.empty()) {
      error.message = "response consumer rejected response data";
    }
    error.provider_detail =
        http_policy::sanitize_provider_detail(error.provider_detail);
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
  if (auto status = http_policy::validate_headers(headers); !status) {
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

} // namespace

namespace http_policy {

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

Status validate_request(const HttpRequest& request, const BodyChunkSink& body_sink) {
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
  error.provider_request_id = sanitize_request_id(request_id);
  error.http_status = static_cast<std::uint16_t>(status);
  return error;
}

// `body` and `provider_namespace` are the adjacent views http.hpp declares.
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

Error classify_curl_error(const int curl_code,
                          const std::optional<Error>& callback_error) {
  if (callback_error) {
    return *callback_error;
  }
  const auto code = static_cast<CURLcode>(curl_code);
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

} // namespace http_policy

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

Result<HttpResult> http_post(const HttpRequest& request,
                             const BodyChunkSink& body_sink) {
  if (auto init = init_http_client(); !init) {
    return std::unexpected(std::move(init.error()));
  }
  if (auto valid = http_policy::validate_request(request, body_sink); !valid) {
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
          static_cast<curl_off_t>(request.max_response_bytes));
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
    auto error = http_policy::classify_curl_error(static_cast<int>(result),
                                                  transfer.callback_error);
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
        http_policy::http_error(transfer.status_code, transfer.provider_request_id,
                                transfer.error_body, request.provider_namespace));
  }
  return HttpResult{
      .status_code = transfer.status_code,
      .provider_request_id = std::move(transfer.provider_request_id),
  };
}

} // namespace harnesscpp::detail
