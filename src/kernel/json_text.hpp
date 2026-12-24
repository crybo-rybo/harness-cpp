#pragma once

#include "kernel/error.hpp"

#include <harnesscpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string_view>

// harness-cpp's text-level JSON operations, which the rest of src/ uses. harness-cpp
// has no JSON implementation of its own: these are thin layers over schemacpp's public
// C++23 JSON core (<schemacpp/json.hpp>) that report a failure as a harness-cpp Error
// under the caller's category. Outside them, parsed JSON is read through
// schemacpp::JsonView and typed values through schemacpp's codec.
//
// Text that is not JSON fails with `<failure_message>: <why and where>`, where the
// second part is schemacpp::JsonView::parse()'s sentence. That sentence holds only
// fixed words and a position, so it repeats none of the text. A root of the wrong
// kind fails with `failure_message` alone.
namespace harnesscpp::detail {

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

// The text of a tool's or answer's JSON Schema without the whitespace between its
// tokens. The root must be an object that every request can nest. Nothing else is
// rewritten: a model generally writes its output in the order the schema lists the
// properties, so sorting the keys, as JsonView::to_json() does, would undo the order
// in which their author declared them.
[[nodiscard]] Result<schemacpp::Json> compact_schema(std::string_view text,
                                                     std::string_view subject);

// Whether a JSON Schema's root describes a JSON object (type "object", a $ref to
// one, or an anyOf/oneOf whose branches all do).
[[nodiscard]] bool schema_describes_object(const schemacpp::JsonView& root);

// `{"error":<message>}`, with the message quoted by schemacpp::escape_json_string.
[[nodiscard]] schemacpp::Json make_json_error_object(std::string_view message);

} // namespace harnesscpp::detail
