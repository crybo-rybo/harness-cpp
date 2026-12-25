#include <cstddef>
#include <harnesscpp/error.hpp>
#include <harnesscpp/events.hpp>
#include <meta>
#include <string>
#include <string_view>

namespace harnesscpp {
namespace {

template <typename Enum>
[[nodiscard]] std::string_view enumerator_name(const Enum value) noexcept {
  template for (constexpr auto enumerator :
                std::define_static_array(std::meta::enumerators_of(^^Enum))) {
    if (value == [:enumerator:]) {
      return std::meta::identifier_of(enumerator);
    }
  }
  return "unknown";
}

void append_context(std::string& context, const std::string_view label,
                    const std::string_view value) {
  if (!value.empty()) {
    context.append(context.empty() ? "" : ", ").append(label).append(value);
  }
}

// Collapses CRLF to one space, replaces other line breaks and tabs with spaces, and
// drops C0, DEL, and UTF-8 C1 controls (U+0080..U+009F).
[[nodiscard]] std::string clean_line(const std::string_view text) {
  std::string clean;
  clean.reserve(text.size());
  for (std::size_t index = 0; index < text.size();) {
    const auto byte = static_cast<unsigned char>(text[index]);
    if (byte == '\r') {
      clean.push_back(' ');
      index += (index + 1 < text.size() && text[index + 1] == '\n') ? 2U : 1U;
    } else if (byte == '\n' || byte == '\t') {
      clean.push_back(' ');
      ++index;
    } else if (byte < 0x20U || byte == 0x7FU) {
      ++index;
    } else if (byte == 0xC2U && index + 1 < text.size() &&
               static_cast<unsigned char>(text[index + 1]) >= 0x80U &&
               static_cast<unsigned char>(text[index + 1]) < 0xA0U) {
      index += 2U;
    } else {
      clean.push_back(text[index]);
      ++index;
    }
  }
  return clean;
}

} // namespace

std::string_view to_string(const ErrorCategory category) noexcept {
  return enumerator_name(category);
}

std::string_view to_string(const FinishReason reason) noexcept {
  return enumerator_name(reason);
}

std::string describe(const Error& error) {
  std::string line{to_string(error.category)};
  if (!error.message.empty()) {
    line.append(": ").append(error.message);
  }
  std::string context;
  if (error.http_status != 0) {
    append_context(context, "HTTP ", std::to_string(error.http_status));
  }
  append_context(context, "", error.provider_detail);
  append_context(context, "request ", error.provider_request_id);
  if (!context.empty()) {
    line.append(" (").append(context).append(")");
  }
  if (!error.provider_message.empty()) {
    line.append(": ").append(error.provider_message);
  }
  // A decode failure lists one issue per line, and a host can build an Error with any
  // text.
  return clean_line(line);
}

} // namespace harnesscpp
