#include "kernel/kernel.hpp"

#include "kernel/retry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace harnesscpp::detail {
namespace {

using MillisecondsRep = std::chrono::milliseconds::rep;

[[nodiscard]] std::chrono::milliseconds
exponential_delay(const RetryPolicy& policy,
                  const std::chrono::milliseconds max_backoff,
                  const std::uint32_t failed_attempt) noexcept {
  constexpr auto rep_max = std::numeric_limits<MillisecondsRep>::max();
  auto value = std::max(policy.initial_backoff.count(), MillisecondsRep{0});
  for (std::uint32_t attempt = 1; attempt < failed_attempt; ++attempt) {
    if (value > rep_max / 2) {
      value = rep_max;
      break;
    }
    value *= 2;
  }
  return std::min(std::chrono::milliseconds{value}, max_backoff);
}

[[nodiscard]] MillisecondsRep saturating_round(const std::chrono::milliseconds base,
                                               const double factor) noexcept {
  constexpr auto rep_max = std::numeric_limits<MillisecondsRep>::max();
  const auto scaled = static_cast<double>(base.count()) * factor;
  if (!std::isfinite(scaled) || scaled >= static_cast<double>(rep_max)) {
    return rep_max;
  }
  return static_cast<MillisecondsRep>(std::llround(scaled));
}

} // namespace

std::uint64_t mix_seed(std::uint64_t value) noexcept {
  value += std::uint64_t{0x9E3779B97F4A7C15};
  value = (value ^ (value >> 30U)) * std::uint64_t{0xBF58476D1CE4E5B9};
  value = (value ^ (value >> 27U)) * std::uint64_t{0x94D049BB133111EB};
  return value ^ (value >> 31U);
}

bool is_retryable(const ErrorCategory category) noexcept {
  return category == ErrorCategory::rate_limit || category == ErrorCategory::network;
}

double retry_jitter_sample(const std::uint64_t seed, const TurnId turn_id,
                           const std::uint32_t failed_attempt) noexcept {
  const auto value = mix_seed(
      seed ^ turn_id.value ^
      (static_cast<std::uint64_t>(failed_attempt) * std::uint64_t{0x9E3779B97F4A7C15}));
  constexpr double maximum_unit_value = 9007199254740991.0;
  const auto unit = static_cast<double>(value >> 11U) / maximum_unit_value;
  return (unit * 2.0) - 1.0;
}

std::chrono::milliseconds
retry_delay(const RetryPolicy& policy, const std::uint32_t failed_attempt,
            const std::optional<std::chrono::milliseconds> retry_after,
            const double jitter_sample) noexcept {
  const auto max_backoff = std::max(policy.max_backoff, std::chrono::milliseconds{0});
  const auto base = exponential_delay(policy, max_backoff,
                                      std::max(failed_attempt, std::uint32_t{1}));
  const auto factor = 1.0 + (std::clamp(policy.jitter_ratio, 0.0, 1.0) *
                             std::clamp(jitter_sample, -1.0, 1.0));
  const auto backoff =
      std::min(std::chrono::milliseconds{saturating_round(base, factor)}, max_backoff);
  // The server refuses a retry that comes before its own delay, so nothing shortens it.
  return std::max(backoff, retry_after.value_or(std::chrono::milliseconds{0}));
}

} // namespace harnesscpp::detail
