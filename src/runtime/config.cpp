#include "runtime/config.hpp"

#include "kernel/transport/transport.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

namespace scry::detail {
namespace {

[[nodiscard]] Status invalid(std::string message) {
  return std::unexpected(Error{
      .category = ErrorCategory::invalid_config,
      .message = std::move(message),
  });
}

[[nodiscard]] bool positive_limits(const ResourceLimits& limits) noexcept {
  return limits.max_pending_turns > 0 && limits.max_sse_event_bytes > 0 &&
         limits.max_response_bytes > 0 && limits.max_tool_arguments_bytes > 0 &&
         limits.max_tool_result_bytes > 0 &&
         limits.max_queued_event_bytes_per_turn > 0 &&
         limits.max_conversation_bytes > 0;
}

[[nodiscard]] bool valid_http_url(const std::string_view value) noexcept {
  constexpr auto http = std::string_view{"http://"};
  constexpr auto https = std::string_view{"https://"};
  const auto scheme_size = value.starts_with(https)
                               ? https.size()
                               : (value.starts_with(http) ? http.size() : 0);
  if (scheme_size == 0 || scheme_size == value.size()) {
    return false;
  }
  if (value.find_first_of("?# \t\r\n") != std::string_view::npos) {
    return false;
  }
  // substr clamps an npos end, so a URL with no path keeps its whole authority.
  return !value.substr(scheme_size, value.find('/', scheme_size) - scheme_size).empty();
}

[[nodiscard]] Status validate_endpoint(const Config& config) {
  if (!valid_http_url(config.base_url)) {
    return invalid("base_url must be an absolute HTTP or HTTPS URL");
  }
  if (config.model.empty()) {
    return invalid("model must not be empty");
  }
  return {};
}

[[nodiscard]] Status validate_auth(const Config& config) {
  if (config.api_key.find_first_of("\r\n") != std::string::npos) {
    return invalid("api_key must contain no line breaks");
  }
  if (config.dialect == ProviderDialect::anthropic && config.api_key.empty()) {
    return invalid("Anthropic api_key must be present");
  }
  return {};
}

[[nodiscard]] Status validate_reasoning(const Config& config) {
  switch (config.reasoning_mode) {
  case ReasoningMode::provider_default:
    return {};
  case ReasoningMode::disabled:
    if (config.dialect == ProviderDialect::openai_compatible) {
      return {};
    }
    return invalid(
        "reasoning_mode = disabled requires the OpenAI-compatible provider dialect");
  }
  return invalid("reasoning_mode is invalid");
}

[[nodiscard]] Status validate_anthropic_sampling(const SamplingConfig& sampling) {
  if (sampling.temperature &&
      (!std::isfinite(*sampling.temperature) || *sampling.temperature < 0.0 ||
       *sampling.temperature > 1.0)) {
    return invalid("Anthropic temperature must be finite and between 0 and 1");
  }
  if (sampling.top_p && (!std::isfinite(*sampling.top_p) || *sampling.top_p <= 0.0 ||
                         *sampling.top_p > 1.0)) {
    return invalid("top_p must be finite, greater than 0, and at most 1");
  }
  if (!sampling.max_tokens || *sampling.max_tokens == 0) {
    return invalid(
        "Anthropic max_tokens must be set and greater than 0; the Messages API "
        "requires it");
  }
  // The Messages API has no seed. Dropping one silently would let a host believe
  // its runs were seeded when they were not.
  if (sampling.seed) {
    return invalid("seed requires the OpenAI-compatible provider dialect");
  }
  return {};
}

[[nodiscard]] Status validate_openai_sampling(const SamplingConfig& sampling) {
  if (sampling.temperature &&
      (!std::isfinite(*sampling.temperature) || *sampling.temperature < 0.0 ||
       *sampling.temperature > 2.0)) {
    return invalid("OpenAI temperature must be finite and between 0 and 2");
  }
  if (sampling.top_p && (!std::isfinite(*sampling.top_p) || *sampling.top_p < 0.0 ||
                         *sampling.top_p > 1.0)) {
    return invalid("OpenAI top_p must be finite and between 0 and 1");
  }
  // An absent max_tokens is valid for this dialect: the field is omitted from the
  // request and the server default applies.
  if (sampling.max_tokens && *sampling.max_tokens == 0) {
    return invalid("OpenAI max_tokens must be greater than 0 when set");
  }
  return {};
}

[[nodiscard]] Status validate_provider(const Config& config) {
  auto auth = validate_auth(config);
  if (!auth) {
    return auth;
  }
  auto reasoning = validate_reasoning(config);
  if (!reasoning) {
    return reasoning;
  }
  switch (config.dialect) {
  case ProviderDialect::anthropic:
    return validate_anthropic_sampling(config.sampling);
  case ProviderDialect::openai_compatible:
    return validate_openai_sampling(config.sampling);
  }
  return invalid("the configured provider dialect is not available");
}

[[nodiscard]] Status validate_retry_policy(const RetryPolicy& retry) {
  if (retry.max_attempts == 0 || retry.initial_backoff.count() < 0 ||
      retry.max_backoff.count() < 0 || retry.max_elapsed.count() < 0 ||
      retry.initial_backoff > retry.max_backoff || !std::isfinite(retry.jitter_ratio) ||
      retry.jitter_ratio < 0.0 || retry.jitter_ratio > 1.0) {
    return invalid("retry policy is invalid");
  }
  return {};
}

[[nodiscard]] Status validate_runtime_bounds(const Config& config) {
  if (auto timeouts = transport_policy::validate_timeouts(config.timeouts); !timeouts) {
    return timeouts;
  }
  if (!positive_limits(config.limits)) {
    return invalid("resource limits must be greater than 0");
  }
  if (config.limits.max_queued_event_bytes_per_turn <
      minimum_queued_event_bytes_per_turn) {
    return invalid("per-turn queued-event limit must be at least 1024 bytes");
  }
  if (config.max_tool_rounds == 0) {
    return invalid("max_tool_rounds must be greater than 0");
  }
  if (config.max_tool_calls_per_turn == 0) {
    return invalid("max_tool_calls_per_turn must be greater than 0 when set");
  }
  return {};
}

[[nodiscard]] bool collides_with_managed_header(const std::string_view name) noexcept {
  // Every header Scry sets itself for either dialect. A host header with one of
  // these names would either duplicate or shadow a Scry-managed value.
  constexpr std::array<std::string_view, 5> managed{
      "content-type", "accept", "authorization", "x-api-key", "anthropic-version",
  };
  return std::ranges::any_of(managed, [name](const std::string_view reserved) {
    return transport_policy::header_name_equal(name, reserved);
  });
}

[[nodiscard]] Status validate_network_options(const Config& config) {
  if (!transport_policy::validate_headers(config.extra_headers)) {
    return invalid("extra header name or value is invalid");
  }
  const auto collision =
      std::ranges::any_of(config.extra_headers, [](const HttpHeader& header) {
        return collides_with_managed_header(header.name);
      });
  if (collision) {
    return invalid("extra header collides with a Scry-managed header");
  }
  constexpr auto control = std::string_view{"\0\r\n", 3};
  constexpr auto control_and_space = std::string_view{"\0\r\n \t", 5};
  if (config.ca_bundle_path.find_first_of(control) != std::string::npos ||
      config.proxy.find_first_of(control_and_space) != std::string::npos) {
    return invalid("proxy or CA bundle path contains invalid characters");
  }
  return {};
}

} // namespace

Status validate_config(const Config& config) {
  if (auto status = validate_endpoint(config); !status) {
    return status;
  }
  if (auto status = validate_provider(config); !status) {
    return status;
  }
  if (auto status = validate_retry_policy(config.retry); !status) {
    return status;
  }
  if (auto status = validate_runtime_bounds(config); !status) {
    return status;
  }
  return validate_network_options(config);
}

} // namespace scry::detail
