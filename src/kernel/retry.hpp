#pragma once

#include <chrono>
#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <optional>

namespace harnesscpp::detail {

[[nodiscard]] bool is_retryable(ErrorCategory category) noexcept;

// splitmix64's finalizer. Spreads a seed whose bits are unevenly distributed
// (a clock reading, a pointer) across the whole 64-bit range.
[[nodiscard]] std::uint64_t mix_seed(std::uint64_t value) noexcept;

[[nodiscard]] double retry_jitter_sample(std::uint64_t seed, TurnId turn_id,
                                         std::uint32_t failed_attempt) noexcept;

[[nodiscard]] std::chrono::milliseconds
retry_delay(const RetryPolicy& policy, std::uint32_t failed_attempt,
            std::optional<std::chrono::milliseconds> retry_after,
            double jitter_sample) noexcept;

} // namespace harnesscpp::detail
