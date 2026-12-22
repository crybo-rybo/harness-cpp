#include <algorithm>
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
  std::ranges::replace_if(
      line,
      [](const char value) {
        return static_cast<unsigned char>(value) < 0x20U || value == '\x7f';
      },
      ' ');
  return line;
}

} // namespace harnesscpp
