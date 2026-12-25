#pragma once

#include <harnesscpp/error.hpp>
#include <schemacpp/json.hpp>

// What Claude's structured output accepts as the schema of a typed answer.
// The host still checks every answer against its own type, so a schema that says less
// than the host's lets a wrong answer through to that check and never past it.
namespace harnesscpp::detail {

// The schema in the form Claude's `output_config.format` accepts. `oneOf` becomes
// `anyOf`, and a constraint the API refuses, such as `minimum`, becomes a sentence in
// its node's description, where the model still reads it. A schema whose values cannot
// all be written down, such as an object with free keys, is refused with an
// invalid_argument error that names the path: the API would take it and Claude could
// then only answer `{}`. `schema` must hold a JSON object.
[[nodiscard]] Result<schemacpp::Json>
claude_answer_schema(const schemacpp::Json& schema);

} // namespace harnesscpp::detail
