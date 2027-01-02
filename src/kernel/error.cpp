#include "kernel/kernel.hpp"

#include "kernel/error.hpp"

#include <algorithm>
#include <cstddef>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp::detail {
namespace {

constexpr std::size_t shortest_substring_secret = 8;

[[nodiscard]] constexpr bool is_ascii_alnum(const char character) noexcept {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9');
}

// The bytes of the UTF-8 character that starts `text`, or empty when its first
// byte starts no valid character.
[[nodiscard]] std::string_view first_character(const std::string_view text) noexcept {
  for (std::size_t length = 1; length <= 4; ++length) {
    const auto candidate = text.substr(0, length);
    if (schemacpp::is_valid_utf8(candidate)) {
      return candidate;
    }
  }
  return {};
}

// U+0000 to U+001F, U+007F, and the C1 range U+0080 to U+009F.
[[nodiscard]] bool is_control(const std::string_view character) noexcept {
  if (character.empty()) {
    return false;
  }
  const auto lead = static_cast<unsigned char>(character.front());
  return lead < 0x20U || lead == 0x7FU ||
         (character.size() >= 2 && lead == 0xC2U &&
          static_cast<unsigned char>(character[1]) < 0xA0U);
}

// Replaces occurrences of `secret` in prose. Secrets shorter than 8 bytes only match
// on non-alphanumeric token boundaries so a local placeholder such as "x" leaves
// ordinary words intact while short real tokens such as "sk-123" are still redacted.
[[nodiscard]] std::string replace_secret(const std::string_view text,
                                         const std::string_view secret) {
  if (secret.empty()) {
    return std::string{text};
  }
  const bool require_boundaries = secret.size() < shortest_substring_secret;
  std::string redacted;
  redacted.reserve(text.size());
  std::size_t cursor = 0;
  std::size_t search_from = 0;
  for (auto found = text.find(secret, search_from); found != std::string_view::npos;
       found = text.find(secret, search_from)) {
    const auto after = found + secret.size();
    const bool blocked_before =
        require_boundaries && found > 0 && is_ascii_alnum(text[found - 1]);
    const bool blocked_after =
        require_boundaries && after < text.size() && is_ascii_alnum(text[after]);
    if (blocked_before || blocked_after) {
      search_from = found + 1;
      continue;
    }
    redacted.append(text.substr(cursor, found - cursor)).append("[redacted]");
    cursor = after;
    search_from = after;
  }
  redacted.append(text.substr(cursor));
  return redacted;
}

[[nodiscard]] std::string truncate_text(std::string text, const std::size_t maximum) {
  if (text.size() > maximum) {
    auto end = maximum;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
      --end;
    }
    text.resize(end);
  }
  return text;
}

} // namespace

Error make_error(const ErrorCategory category, std::string message,
                 const bool retryable) {
  return Error{
      .category = category,
      .retryable = retryable,
      .message = std::move(message),
  };
}

std::string clean_text(std::string_view text) {
  std::string clean;
  clean.reserve(text.size());
  while (!text.empty()) {
    const auto character = first_character(text);
    if (character == "\n" || character == "\r" || character == "\t") {
      clean.push_back(' ');
    } else if (!character.empty() && !is_control(character)) {
      clean.append(character);
    }
    text.remove_prefix(std::max<std::size_t>(character.size(), 1));
  }
  const auto last = clean.find_last_not_of(' ');
  if (last == std::string::npos) {
    clean.clear();
    return clean;
  }
  clean.erase(last + 1);
  clean.erase(0, clean.find_first_not_of(' '));
  return clean;
}

bool contains_secret(const std::string_view text,
                     const std::string_view secret) noexcept {
  return !secret.empty() && text.find(secret) != std::string_view::npos;
}

// The order of the three steps on the provider's message matters. Cleaning can join
// the halves of a key, so the key is searched for afterwards; a cut can split a key,
// so the text is cut last.
void redact_error(Error& error, const std::string_view key) {
  error.message = replace_secret(error.message, key);
  error.provider_message =
      truncate_text(replace_secret(clean_text(error.provider_message), key),
                    maximum_error_provider_message_bytes);
  if (contains_secret(error.provider_detail, key)) {
    error.provider_detail.clear();
  }
  if (contains_secret(error.provider_request_id, key)) {
    error.provider_request_id.clear();
  }
}

} // namespace harnesscpp::detail

namespace harnesscpp {

Error tool_error(std::string model_message, std::string host_message) {
  return tool_error(
      schemacpp::rejection(std::move(model_message), std::move(host_message)));
}

Error tool_error(schemacpp::Error error) {
  return Error{
      .category = ErrorCategory::tool,
      .message = std::move(error.message),
      .model_message = std::move(error.model_message),
      .issues = std::move(error.issues),
      .tool_stage = error.stage,
      .issues_truncated = error.truncated,
      .json_location = error.location,
  };
}

} // namespace harnesscpp
