# Using schemacpp with harness-cpp

`<harnesscpp/harnesscpp.hpp>` includes both libraries. The
[schemacpp v0.11.0 guide](https://github.com/crybo-rybo/schemacpp/blob/v0.11.0/docs/guide.md)
documents types, annotations, schemas and decoding. This page covers what
harness-cpp adds or does differently.

## Dependency setup

Link `harness-cpp::harness-cpp`. CMake takes the first schemacpp it finds:

1. The `schemacpp::schemacpp` and `schemacpp::json` targets of a parent project.
   Both must come from the same build.
2. An installed 0.11.x package. Set `schemacpp_DIR` to the directory of its
   package configuration if CMake does not find it.
3. [v0.11.0](https://github.com/crybo-rybo/schemacpp/releases/tag/v0.11.0) from
   GitHub, or your checkout if you set `FETCHCONTENT_SOURCE_DIR_SCHEMACPP`. Set
   `HARNESSCPP_FETCH_SCHEMACPP=OFF` to make this an error instead.

Rebuild harness-cpp and your application together when you change schemacpp.

## Raw JSON and duplicate keys

On its own, `schemacpp::decode` keeps the source text of a `Json`, `JsonObject`
or `JsonArray` member. In harness-cpp that text is always canonical: sorted keys
and normalized whitespace, escapes and numbers. A number can lose digits, so
`0.10000000000000000001` becomes `0.1`. Send such values as strings.

| JSON from | A repeated key |
|---|---|
| The model, as tool arguments | Ends the turn with `ErrorCategory::protocol`, at any depth |
| The model, as a typed answer | Sends the answer back for correction |
| Your tool's result or `Conversation::from_json()` | The last value wins |

## Bytes and size limits

A `std::vector<std::byte>` member travels as a Base64 string. The model reads it
as text. It does not become a provider's native image input.

`limits.max_tool_arguments_bytes` and `limits.max_tool_result_bytes` count the
serialized JSON. Budget four characters for every three bytes, rounded up, plus
quotes, keys and punctuation: `{"data":"SGk="}` holds two bytes and counts as 15.
To limit the decoded size, put a `schemacpp::check` on the member. It runs after
decoding, so keep the wire limits as well.
