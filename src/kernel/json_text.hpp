#pragma once

#include "kernel/error.hpp"

#include <schemacpp/json.hpp>
#include <scry/error.hpp>
#include <string_view>

// Scry's text-level JSON operations, which the rest of src/ uses. Scry has no
// JSON implementation of its own: these are thin layers over schemacpp's public
// C++23 JSON core (<schemacpp/json.hpp>) that report a failure as a Scry Error
// under the caller's category. Outside them, parsed JSON is read through
// schemacpp::JsonView and typed values through schemacpp's codec.
//
// Text that is not JSON fails with `<failure_message>: <why and where>`, where the
// second part is schemacpp::JsonView::parse()'s sentence. That sentence holds only
// fixed words and a position, so it repeats none of the text. A root of the wrong
// kind fails with `failure_message` alone.
namespace scry::detail {

// Validates JSON text without materializing a document; see
// schemacpp::is_valid_json. The object variant also requires the root to be an
// object.
[[nodiscard]] Status validate_json(std::string_view input, ErrorCategory category,
                                   std::string_view failure_message);

[[nodiscard]] Status validate_json_object(std::string_view input,
                                          ErrorCategory category,
                                          std::string_view failure_message);

// Whether the first byte after leading whitespace opens an object. Only that byte
// is read, so the rest of the text must be valid JSON already or be validated
// separately.
[[nodiscard]] bool json_root_is_object(std::string_view text) noexcept;

// Parses JSON text whose root must be an object. A duplicate-key rejection
// never quotes the offending name, which may contain model output.
[[nodiscard]] Result<schemacpp::JsonView>
parse_json_object(std::string_view text, ErrorCategory category,
                  std::string_view failure_message,
                  schemacpp::JsonParseOptions options = {});

// Rewrites JSON text in canonical form, as schemacpp::JsonView::to_json() writes
// it: object keys in lexical order, no insignificant whitespace, and the
// canonical spelling of every number and string escape.
[[nodiscard]] Result<schemacpp::Json>
canonicalize_json(const schemacpp::Json& json, ErrorCategory category,
                  std::string_view failure_message);

[[nodiscard]] Result<schemacpp::Json>
canonicalize_json_object(const schemacpp::Json& json, ErrorCategory category,
                         std::string_view failure_message);

// `{"error":<message>}`, with the message quoted by schemacpp::escape_json_string.
[[nodiscard]] schemacpp::Json make_json_error_object(std::string_view message);

// A double spelled as the canonical writer spells it; see
// schemacpp::format_json_number. A non-finite value is written as null.
[[nodiscard]] schemacpp::Json canonical_json_number(double value);

} // namespace scry::detail
