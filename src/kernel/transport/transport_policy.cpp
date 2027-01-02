#include "kernel/kernel.hpp"

#include "kernel/error.hpp"
#include "kernel/transport/transport.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {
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
} // namespace harnesscpp::detail
