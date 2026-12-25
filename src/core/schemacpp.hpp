#pragma once

#include <schemacpp/error.hpp>
#include <string>
#include <string_view>

namespace harnesscpp::detail {

// Words a schemacpp codec failure as a harness-cpp diagnostic about `subject`. A
// failure located in the value carries `<path> <reason>` text, so it reads
// `Conversation document at $.messages[0].role is a required member`; a decode
// that found several issues has one such line for each, and the subject leads the
// first. A failure of the whole text, such as an encoded string that is not UTF-8
// or text that JsonView::parse() rejects, has no path and reads `<subject>:
// <reason>`.
[[nodiscard]] inline std::string describe_codec_failure(const std::string_view subject,
                                                        const schemacpp::Error& error) {
  std::string text{subject};
  text.append(error.message.starts_with('$') ? " at " : ": ").append(error.message);
  return text;
}

} // namespace harnesscpp::detail
