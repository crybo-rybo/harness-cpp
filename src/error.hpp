#pragma once

#include <cstddef>
#include <harnesscpp/error.hpp>
#include <string>
#include <string_view>

namespace harnesscpp::detail {

inline constexpr std::size_t maximum_error_provider_message_bytes = 1024;
inline constexpr std::size_t maximum_request_id_bytes = 256;

[[nodiscard]] Error make_error(ErrorCategory category, std::string message,
                               bool retryable = false);

// Strips invalid UTF-8, control characters, and surrounding spaces so provider
// text or an API key can be matched and shown safely.
[[nodiscard]] std::string clean_text(std::string_view text);

// Reports whether non-empty `secret` appears in `text`.
[[nodiscard]] bool contains_secret(std::string_view text,
                                   std::string_view secret) noexcept;

// Accepts only bounded safe ASCII request IDs (up to 256 bytes, no control bytes,
// whitespace, or unsafe characters) that do not contain `secret`. Returns empty
// when rejected.
[[nodiscard]] std::string sanitize_request_id(std::string_view value,
                                              std::string_view secret = {});

// Removes `key` (already normalized with clean_text) from every diagnostic field
// of `error`, sanitizes provider_request_id, and cleans/bounds provider_message.
void redact_error(Error& error, std::string_view key);

} // namespace harnesscpp::detail
