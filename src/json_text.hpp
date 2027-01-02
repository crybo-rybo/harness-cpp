#pragma once

#include "error.hpp"

#include <harnesscpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string_view>

namespace harnesscpp::detail {

[[nodiscard]] Status validate_json(std::string_view input, ErrorCategory category,
                                   std::string_view failure_message);

[[nodiscard]] Status validate_json_object(std::string_view input,
                                          ErrorCategory category,
                                          std::string_view failure_message);

[[nodiscard]] bool json_root_is_object(std::string_view text) noexcept;

[[nodiscard]] Result<schemacpp::JsonView>
parse_json_object(std::string_view text, ErrorCategory category,
                  std::string_view failure_message,
                  schemacpp::JsonParseOptions options = {});

[[nodiscard]] Result<schemacpp::Json> compact_schema(std::string_view text,
                                                     std::string_view subject);

[[nodiscard]] schemacpp::Json make_json_error_object(std::string_view message);

} // namespace harnesscpp::detail
