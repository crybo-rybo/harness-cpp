#include "runtime/config.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/harness.hpp>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

using namespace std::chrono_literals;
using harnesscpp::Config;

[[nodiscard]] Config valid_config() {
  return {
      .base_url = "https://example.test",
      .api_key = "test-key",
      .model = "model",
  };
}

[[nodiscard]] Config openai_config() {
  auto config = valid_config();
  config.dialect = harnesscpp::ProviderDialect::openai_compatible;
  return config;
}

constexpr double not_a_number = std::numeric_limits<double>::quiet_NaN();
constexpr double infinite = std::numeric_limits<double>::infinity();

constexpr std::string_view bad_url = "base_url must be an absolute HTTP or HTTPS URL";
constexpr std::string_view line_break_key = "api_key must contain no line breaks";
constexpr std::string_view anthropic_temperature =
    "Anthropic temperature must be finite and between 0 and 1";
constexpr std::string_view anthropic_top_p =
    "top_p must be finite, greater than 0, and at most 1";
constexpr std::string_view anthropic_max_tokens =
    "Anthropic max_tokens must be set and greater than 0; the Messages API requires it";
constexpr std::string_view openai_temperature =
    "OpenAI temperature must be finite and between 0 and 2";
constexpr std::string_view openai_top_p =
    "OpenAI top_p must be finite and between 0 and 1";
constexpr std::string_view bad_retry = "retry policy is invalid";
constexpr std::string_view bad_timeouts =
    "transport timeouts must be greater than 0 (transfer may be unset)";
constexpr std::string_view bad_header = "extra header name or value is invalid";
constexpr std::string_view header_collision =
    "extra header collides with a harness-cpp-managed header";
constexpr std::string_view bad_path =
    "proxy or CA bundle path contains invalid characters";

struct Rejection {
  std::string_view name{};
  Config config{};
  std::string_view message{};
};

template <typename Mutate>
[[nodiscard]] Config with(Mutate mutate, Config config = valid_config()) {
  mutate(config);
  return config;
}

[[nodiscard]] Config with_header(std::string name, std::string value) {
  return with([&](Config& c) {
    c.extra_headers = {
        harnesscpp::HttpHeader{.name = std::move(name), .value = std::move(value)}};
  });
}

void require_rejected(const Config& config, const std::string_view message) {
  const auto status = harnesscpp::detail::validate_config(config);
  REQUIRE_FALSE(status);
  CHECK(status.error().category == harnesscpp::ErrorCategory::invalid_config);
  CHECK(status.error().message == message);
}

} // namespace

TEST_CASE("configuration accepts every valid shape") {
  const Config accepted[] = {
      valid_config(),
      with([](Config& c) { c.base_url = "http://localhost:8080/v1"; }),
      with([](Config& c) {
        c.extra_headers = {
            harnesscpp::HttpHeader{.name = "x-harnesscpp-example", .value = "1"}};
        c.proxy = "http://proxy.internal:3128";
        c.ca_bundle_path = "/etc/ssl/certs/corporate.pem";
      }),
      with_header("x-harnesscpp-example", "before\tafter"),
      with([](Config& c) { c.max_tool_calls_per_turn.reset(); }),
      with([](Config& c) { c.max_tool_calls_per_turn = 1; }),
      with([](Config& c) { c.timeouts.transfer = {}; }),
      with([](Config& c) { c.prompt_caching = true; }),
      with([](Config& c) { c.reasoning_mode = harnesscpp::ReasoningMode::disabled; },
           openai_config()),
      // An unset max_tokens is omitted from the request; the server default applies.
      with([](Config& c) { c.sampling.max_tokens.reset(); }, openai_config()),
  };
  for (const auto& config : accepted) {
    CHECK(harnesscpp::detail::validate_config(config));
  }

  for (const std::optional<double> temp :
       {std::optional<double>{}, std::optional{0.0}, std::optional{1.0}}) {
    CHECK(harnesscpp::detail::validate_config(
        with([temp](Config& c) { c.sampling.temperature = temp; })));
  }

  // OpenAI-compatible local servers need no auth and take wider sampling bounds.
  for (const std::optional<double> temp :
       {std::optional<double>{}, std::optional{0.0}, std::optional{1.5}}) {
    CHECK(harnesscpp::detail::validate_config(
        with([temp](Config& c) { c.sampling.temperature = temp; }, openai_config())));
  }
  CHECK(harnesscpp::detail::validate_config(with(
      [](Config& c) {
        c.api_key.clear();
        c.sampling.temperature = 2.0;
        c.sampling.top_p = 0.0;
      },
      openai_config())));

  // Every seed value is the server's to interpret, including both extremes.
  for (const auto seed :
       {std::uint32_t{0}, std::numeric_limits<std::uint32_t>::max()}) {
    CHECK(harnesscpp::detail::validate_config(
        with([seed](Config& c) { c.sampling.seed = seed; }, openai_config())));
  }
}

TEST_CASE("configuration rejects invalid URLs") {
  const auto url = GENERATE(std::string_view{""}, "https://", "https:///",
                            "ftp://example.test", "https://example.test?version=1",
                            "https://example.test#fragment", "https://example .test");
  CAPTURE(url);
  require_rejected(with([url](Config& c) { c.base_url = std::string{url}; }), bad_url);
}

TEST_CASE("configuration rejects invalid or colliding headers") {
  struct HeaderCase {
    std::string_view name{};
    std::string_view value{};
    std::string_view message{};
  };
  const auto [name, value, message] = GENERATE(
      HeaderCase{"", "1", bad_header}, HeaderCase{"x harnesscpp", "1", bad_header},
      HeaderCase{"x-harnesscpp-example", "1\r\nx-evil: 2", bad_header},
      // Every control byte but tab is rejected: curl takes a C string, so NUL
      // truncates.
      HeaderCase{"x-harnesscpp-example", std::string_view{"before\0after", 12},
                 bad_header},
      HeaderCase{"x-harnesscpp-example",
                 "before\x01"
                 "after",
                 bad_header},
      HeaderCase{"x-harnesscpp-example",
                 "before\x7f"
                 "after",
                 bad_header},
      HeaderCase{"Content-Type", "text/plain", header_collision},
      HeaderCase{"X-Api-Key", "other", header_collision});
  CAPTURE(name, value);
  require_rejected(with_header(std::string{name}, std::string{value}), message);
}

TEST_CASE("configuration rejects invalid sampling parameters") {
  struct SamplingCase {
    bool openai{};
    bool is_temp{};
    double value{};
    std::string_view message{};
  };
  const auto [openai, is_temp, value, message] =
      GENERATE(SamplingCase{false, true, not_a_number, anthropic_temperature},
               SamplingCase{false, true, infinite, anthropic_temperature},
               SamplingCase{false, true, -0.1, anthropic_temperature},
               SamplingCase{false, true, 1.01, anthropic_temperature},
               SamplingCase{false, false, not_a_number, anthropic_top_p},
               SamplingCase{false, false, 0.0, anthropic_top_p},
               SamplingCase{false, false, -0.1, anthropic_top_p},
               SamplingCase{false, false, 1.1, anthropic_top_p},
               SamplingCase{true, true, not_a_number, openai_temperature},
               SamplingCase{true, true, infinite, openai_temperature},
               SamplingCase{true, true, -0.01, openai_temperature},
               SamplingCase{true, true, 2.01, openai_temperature},
               SamplingCase{true, false, not_a_number, openai_top_p},
               SamplingCase{true, false, -0.01, openai_top_p},
               SamplingCase{true, false, 1.01, openai_top_p});
  CAPTURE(openai, is_temp, value);
  auto config = openai ? openai_config() : valid_config();
  if (is_temp) {
    config.sampling.temperature = value;
  } else {
    config.sampling.top_p = value;
  }
  require_rejected(config, message);
}

TEST_CASE("configuration rejects each invalid field with its own message") {
  const Rejection rejections[] = {
      {"empty model", with([](Config& c) { c.model.clear(); }),
       "model must not be empty"},
      // Auth.
      {"Anthropic without a key", with([](Config& c) { c.api_key.clear(); }),
       "Anthropic api_key must be present"},
      {"key with line breaks", with([](Config& c) { c.api_key = "unsafe\r\nheader"; }),
       line_break_key},
      {"OpenAI key with line breaks",
       with([](Config& c) { c.api_key = "unsafe\r\nheader"; }, openai_config()),
       line_break_key},
      // Reasoning and dialect. The enum casts reach the -Wreturn-type fallbacks.
      {"Anthropic with a deferred answer format",
       with([](Config& c) { c.defer_answer_format = true; }),
       "defer_answer_format requires the OpenAI-compatible provider dialect"},
      {"Anthropic reasoning disabled",
       with([](Config& c) { c.reasoning_mode = harnesscpp::ReasoningMode::disabled; }),
       "reasoning_mode = disabled requires the OpenAI-compatible provider dialect"},
      {"unknown reasoning mode", with([](Config& c) {
         c.reasoning_mode = static_cast<harnesscpp::ReasoningMode>(
             std::numeric_limits<std::uint8_t>::max());
       }),
       "reasoning_mode is invalid"},
      {"OpenAI prompt caching",
       with([](Config& c) { c.prompt_caching = true; }, openai_config()),
       "prompt_caching requires the Anthropic provider dialect"},
      {"unknown dialect", with([](Config& c) {
         c.dialect = static_cast<harnesscpp::ProviderDialect>(
             std::numeric_limits<std::uint8_t>::max());
       }),
       "the configured provider dialect is not available"},
      // Sampling integer & dialect fields.
      {"Anthropic max_tokens unset",
       with([](Config& c) { c.sampling.max_tokens.reset(); }), anthropic_max_tokens},
      {"Anthropic max_tokens zero", with([](Config& c) { c.sampling.max_tokens = 0; }),
       anthropic_max_tokens},
      {"Anthropic seed", with([](Config& c) { c.sampling.seed = 42; }),
       "seed requires the OpenAI-compatible provider dialect"},
      {"OpenAI max_tokens zero",
       with([](Config& c) { c.sampling.max_tokens = 0; }, openai_config()),
       "OpenAI max_tokens must be greater than 0 when set"},
      // Retry policy.
      {"zero attempts", with([](Config& c) { c.retry.max_attempts = 0; }), bad_retry},
      {"initial above max backoff",
       with([](Config& c) { c.retry.initial_backoff = c.retry.max_backoff + 1ms; }),
       bad_retry},
      {"negative initial backoff",
       with([](Config& c) { c.retry.initial_backoff = -1ms; }), bad_retry},
      {"negative max backoff", with([](Config& c) { c.retry.max_backoff = -1ms; }),
       bad_retry},
      {"negative max elapsed", with([](Config& c) { c.retry.max_elapsed = -1ms; }),
       bad_retry},
      {"infinite jitter", with([](Config& c) { c.retry.jitter_ratio = infinite; }),
       bad_retry},
      {"negative jitter", with([](Config& c) { c.retry.jitter_ratio = -0.1; }),
       bad_retry},
      {"jitter above 1", with([](Config& c) { c.retry.jitter_ratio = 1.1; }),
       bad_retry},
      // Runtime bounds.
      {"zero connect timeout", with([](Config& c) { c.timeouts.connect = {}; }),
       bad_timeouts},
      {"zero idle timeout", with([](Config& c) { c.timeouts.idle = {}; }),
       bad_timeouts},
      {"zero transfer timeout", with([](Config& c) { c.timeouts.transfer = 0ms; }),
       bad_timeouts},
      {"negative transfer timeout", with([](Config& c) { c.timeouts.transfer = -1ms; }),
       bad_timeouts},
      {"undersized queued-event limit",
       with([](Config& c) { c.limits.max_queued_event_bytes_per_turn = 4095; }),
       "per-turn queued-event limit must be at least 4096 bytes"},
      {"zero tool rounds", with([](Config& c) { c.max_tool_rounds = 0; }),
       "max_tool_rounds must be greater than 0"},
      {"zero tool calls", with([](Config& c) { c.max_tool_calls_per_turn = 0; }),
       "max_tool_calls_per_turn must be greater than 0 when set"},
      // Network paths.
      {"proxy with a space", with([](Config& c) { c.proxy = "http://a b"; }), bad_path},
      {"CA bundle with a line break",
       with([](Config& c) { c.ca_bundle_path = "/etc/ssl/ca\n.pem"; }), bad_path},
  };
  for (const auto& rejection : rejections) {
    INFO(rejection.name);
    require_rejected(rejection.config, rejection.message);
  }
}

TEST_CASE("configuration accepts the default resource limits") {
  auto config = valid_config();
  config.limits = harnesscpp::ResourceLimits{};
  CHECK(harnesscpp::detail::validate_config(config));
}

TEST_CASE("configuration rejects a zero value for every resource limit") {
  struct LimitCase {
    std::string_view name{};
    std::size_t harnesscpp::ResourceLimits::* member{};
  };
  const auto [name, member] = GENERATE(
      LimitCase{"max_pending_turns", &harnesscpp::ResourceLimits::max_pending_turns},
      LimitCase{"max_concurrent_requests",
                &harnesscpp::ResourceLimits::max_concurrent_requests},
      LimitCase{"max_sse_event_bytes",
                &harnesscpp::ResourceLimits::max_sse_event_bytes},
      LimitCase{"max_response_bytes", &harnesscpp::ResourceLimits::max_response_bytes},
      LimitCase{"max_tool_arguments_bytes",
                &harnesscpp::ResourceLimits::max_tool_arguments_bytes},
      LimitCase{"max_tool_result_bytes",
                &harnesscpp::ResourceLimits::max_tool_result_bytes},
      LimitCase{"max_queued_event_bytes_per_turn",
                &harnesscpp::ResourceLimits::max_queued_event_bytes_per_turn},
      LimitCase{"max_conversation_bytes",
                &harnesscpp::ResourceLimits::max_conversation_bytes});
  CAPTURE(name);
  auto config = valid_config();
  config.limits.*member = 0;
  require_rejected(config, "resource limits must be greater than 0");
}

TEST_CASE("Harness::validate runs the create-time configuration checks") {
  CHECK(harnesscpp::Harness::validate(valid_config()));

  const auto rejected =
      harnesscpp::Harness::validate(with([](Config& c) { c.model.clear(); }));
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == harnesscpp::ErrorCategory::invalid_config);
  CHECK(rejected.error().message == "model must not be empty");

  CHECK_FALSE(harnesscpp::Harness::validate(Config{}));
}

TEST_CASE(
    "worker thread startup failures are translated without hiding allocation failure") {
  const auto unavailable = harnesscpp::detail::translate_worker_start_failure<int>([] {
    throw std::system_error{
        std::make_error_code(std::errc::resource_unavailable_try_again)};
    return 0;
  });
  REQUIRE_FALSE(unavailable);
  CHECK(unavailable.error().category == harnesscpp::ErrorCategory::resource_limit);
  CHECK(unavailable.error().message == "Harness worker thread could not be started");

  CHECK_THROWS_AS(harnesscpp::detail::translate_worker_start_failure<int>([] {
                    throw std::bad_alloc{};
                    return 0;
                  }),
                  std::bad_alloc);
}
