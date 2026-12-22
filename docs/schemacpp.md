# Using schema-cpp with harness-cpp

`<harnesscpp/harnesscpp.hpp>` includes both libraries. The
[schema-cpp v0.12.0 guide](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md)
documents types, annotations, schemas and decoding. This page covers what
harness-cpp adds or does differently.

The library was called schemacpp before 0.12. Its C++ namespace and include paths
still are.

## Dependency setup

Link `harness-cpp::harness-cpp`. CMake takes the first schema-cpp it finds:

1. The `schema-cpp::schema-cpp` and `schema-cpp::json` targets of a parent project.
   Both must come from the same build.
2. An installed 0.12.x package. Set `schema-cpp_DIR` to the directory of its
   package configuration if CMake does not find it.
3. [v0.12.0](https://github.com/crybo-rybo/schema-cpp/releases/tag/v0.12.0) from
   GitHub, or your checkout if you set `FETCHCONTENT_SOURCE_DIR_SCHEMA-CPP`. Set
   `HARNESSCPP_FETCH_SCHEMACPP=OFF` to make this an error instead.

Rebuild harness-cpp and your application together when you change schema-cpp.

## Upgrading from schema-cpp 0.11

- Schemas list members in declaration order instead of alphabetically, in requests
  and in `ToolRegistry::to_json()`. Models generally answer in that order, so check
  the order of your answer types. Stored or compared manifests differ.
- Hand-written schemas are sent as you wrote them, without the whitespace.
  harness-cpp used to sort their keys.
- A tool with two or more default arguments no longer compiles. Take a struct.
- `ToolCall::error` is now set for a tool that threw a `std::exception`.
- Replace `FETCHCONTENT_SOURCE_DIR_SCHEMACPP` and `schemacpp_DIR` with the names
  above. A parent project that supplies the targets needs schema-cpp 0.12.

The schema-cpp guide lists
[every change to its own API](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md#upgrading-from-011).

## Schema options

| Mode | Use it when |
|---|---|
| `standard` (default) | You want the schema to state the most, for any provider |
| `compact` | The provider supports local JSON Schema references. [Repeated definitions are shared](guide.md#declare-tools) |
| `strict` | The provider is Claude or OpenAI. [It holds the model to the schema](guide.md#have-the-provider-enforce-a-schema) |

For example, `tools.add<schemacpp::SchemaMode::strict>(std::move(box))`.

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
