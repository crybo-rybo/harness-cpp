#pragma once

#include <cstddef>
#include <harnesscpp/error.hpp>
#include <string>
#include <string_view>

namespace harnesscpp::detail {

// The longest Error::provider_message, which its documentation promises.
inline constexpr std::size_t maximum_error_provider_message_bytes = 1024;

// The library's shared private Error factory. It lives in the bottom layer so
// every layer can construct errors without depending on an unrelated subsystem
// such as JSON.
[[nodiscard]] Error make_error(ErrorCategory category, std::string message,
                               bool retryable = false);

// Strips invalid UTF-8, control characters, and surrounding spaces so provider
// text or an API key can be matched and shown safely.
[[nodiscard]] std::string clean_text(std::string_view text);

// Reports whether non-empty `secret` appears in `text`.
[[nodiscard]] bool contains_secret(std::string_view text,
                                   std::string_view secret) noexcept;

// Removes `key` (already normalized with clean_text) from every diagnostic field
// of `error` and cleans/bounds provider_message.
void redact_error(Error& error, std::string_view key);

} // namespace harnesscpp::detail
