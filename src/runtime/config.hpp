#pragma once

#include <cstddef>
#include <functional>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <system_error>
#include <utility>

namespace harnesscpp {
struct ConversationConfig;
struct SamplingOverrides;
} // namespace harnesscpp

namespace harnesscpp::detail {

// The longest Error::provider_message, which its documentation promises.
inline constexpr std::size_t maximum_provider_message_bytes = 1024;

// The worker keeps this many bytes of every turn's queued-event budget for the
// terminal event, so a turn's outcome always fits in the queue. It holds a full
// provider message, detail, and request identifier beside harness-cpp's own message.
inline constexpr std::size_t terminal_event_reserve = 2048;

// The smallest max_queued_event_bytes_per_turn that validation accepts. It
// exceeds the reserve, so the worker's streamed-event limit never underflows.
inline constexpr std::size_t minimum_queued_event_bytes_per_turn = 4096;

static_assert(minimum_queued_event_bytes_per_turn > terminal_event_reserve,
              "the per-turn queued-event minimum must exceed the terminal reserve");

[[nodiscard]] Status validate_config(const Config& config);

// Merges per-field sampling overrides onto a Harness's base sampling config.
// Each engaged field in `override` wins; unset fields inherit from `base`.
[[nodiscard]] SamplingConfig merge_sampling(const SamplingConfig& base,
                                            const SamplingOverrides& override) noexcept;

// Checks what a Conversation overrides under the rules its Harness's Config passed.
// A failure is ErrorCategory::invalid_argument, because send() reports it.
[[nodiscard]] Status validate_conversation(const ConversationConfig& conversation,
                                           const Config& config);

template <typename Value, typename Operation>
[[nodiscard]] Result<Value> translate_worker_start_failure(Operation&& operation) {
  try {
    return Result<Value>{
        std::in_place,
        std::invoke(std::forward<Operation>(operation)),
    };
  } catch (const std::system_error&) {
    return std::unexpected(Error{
        .category = ErrorCategory::resource_limit,
        .message = "Harness worker thread could not be started",
    });
  }
}

} // namespace harnesscpp::detail
