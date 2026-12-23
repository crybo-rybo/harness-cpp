# Using schema-cpp with harness-cpp

Include `<harnesscpp/harnesscpp.hpp>` to use both libraries. Use `schemacpp::`
for annotations and JSON types. Use `harnesscpp::` to register tools and
send messages.

## Dependency setup

Link `harness-cpp::harness-cpp`. CMake looks for existing `schema-cpp::schema-cpp`
and `schema-cpp::json` targets first. It then checks for an installed schema-cpp
0.12 package. If neither is available, it fetches
[schema-cpp v0.12.0](https://github.com/crybo-rybo/schema-cpp/releases/tag/v0.12.0).
The library was called schemacpp before 0.12, and its C++ namespace and include
paths still are.

Both the build and the installed harness-cpp package request schema-cpp 0.12.0.
schema-cpp accepts compatible patches in the same minor series (0.12.x).
When upgrading, rebuild harness-cpp and your application together with the
matching schema-cpp headers and compiled `schema-cpp::json` library. If a parent
project supplies the targets, it must supply both from the same build.

- Set `schema-cpp_DIR` to the directory containing the installed package configuration.
- Set `FETCHCONTENT_SOURCE_DIR_SCHEMA-CPP` to use a local checkout when no
  compatible package or parent targets are available.
- Set `HARNESSCPP_FETCH_SCHEMACPP=OFF` to require an installed package or parent targets.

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
[every change to its own API](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md#upgrading-from-011),
such as `encode_checked(value)`, which is now `encode(value, {.validate = true})`.

## Schema options

| Mode | Use it when |
|---|---|
| `standard` (default) | You want the schema to state the most, for any provider |
| `compact` | The provider supports local JSON Schema references. [Repeated definitions are shared](guide.md#declare-tools) |
| `strict` | The provider is Claude or OpenAI. [It holds the model to the schema](guide.md#have-the-provider-enforce-a-schema) |

For example, `tools.add<schemacpp::SchemaMode::strict>(std::move(box))`.

## Choose a JSON field

Keep the top-level tool arguments and typed answer as objects. Choose the
type of each member by what the application needs to know.

| Member type | What the decoder checks |
|---|---|
| Reflected struct | Named members, their types and any constraints |
| `schemacpp::JsonObject` | An object with arbitrary members |
| `schemacpp::JsonArray` | An array with arbitrary elements |
| `schemacpp::Json` | Any JSON value, including scalars and `null` |

Leave off the member initializer to require a field. For example,
`schemacpp::JsonArray records;` requires an array. With
`schemacpp::JsonArray records{};`, omission gives an empty array. Passing
`null` or an object produces `wrong_type` at `$.records` in either case.
Assigning text to a wrapper does no validation. Use
`schemacpp::encode(value, {.validate = true})` to get structured issues for a hand-built value.

Direct `schemacpp::decode` preserves each raw value's source text without
surrounding whitespace. Set `.canonicalize_json = true` in the decode options
to sort keys and normalize whitespace, escapes and numbers. For example,
`{ "z": 2.50, "a": 1 }` becomes `{"a":1,"z":2.5}`. Normalization can lose
digits in high-precision numbers. harness-cpp rejects duplicate keys anywhere
in live calls before normalization. Tool callbacks and typed answers receive
canonical JSON. Version-1 history restore keeps the last value of a repeated
key for compatibility.

## Send bytes as Base64

Use an owning `std::vector<std::byte>` for a reflected input, result or reply.
The JSON value is a standard padded RFC 4648 Base64 string. The two bytes
of `Hi` become `"SGk="`. A non-string reports `wrong_type`. Invalid characters,
bad padding and nonzero pad bits report `violated_constraint`.

The schema describes a string with `"contentEncoding":"base64"`. You can add
`contentMediaType` to describe the format and use `check` to limit the
decoded byte count.

```cpp
schemacpp::Status small_image(const std::vector<std::byte>& bytes) {
  if (bytes.size() > 4096) {
    return schemacpp::fail("must decode to at most 4096 bytes");
  }
  return {};
}

struct Attachment {
  [[= schemacpp::keyword_string{"contentMediaType", "image/png"},
    = schemacpp::check<&small_image>]]
  std::vector<std::byte> data;
};
```

The media type is schema metadata. It neither verifies a PNG nor enables a
provider's native image input. Check which schema keywords your provider
accepts. The standard schema remains the default.

For encoding only, `std::span<const std::byte>` and `std::span<std::byte>`
borrow existing bytes. C++23 code can include `<schemacpp/json.hpp>` and
link only `schemacpp::json`. `schemacpp::encode_base64(bytes)` returns a
string and `schemacpp::decode_base64(text)` returns an optional byte vector.
Invalid input gives `std::nullopt`. An empty string decodes to an empty vector.

Budget four Base64 characters per group of up to three bytes, plus JSON
quotes, keys and punctuation. For example, `{"data":"SGk="}` takes 15 bytes.
The limits `config.limits.max_tool_arguments_bytes` and
`config.limits.max_tool_result_bytes` count serialized JSON. The application
check runs after decoding. Keep wire limits in place and send prompts as
UTF-8 text.

Run the [offline batch example](guide.md#process-json-records-and-receive-bytes)
to see a rejected input, the corrected call and a typed receipt.

## Integration details

| Feature | How harness-cpp uses it |
|---|---|
| Protocol literals and bounded sequences | Fixed wire values live in the provider types. OpenAI chunks hold at most one choice inline and permit an empty usage chunk. The manifest version is a literal. |
| Declaration order | Registration and typed turns drop only the whitespace of a schema, and requests embed it as is, so the model sees members in the order you declare them. |
| Compact and strict schemas | [Tools and typed answers](guide.md#declare-tools) can share repeated definitions, or be [enforced by the provider](guide.md#have-the-provider-enforce-a-schema). Standard mode stays the default because providers differ in JSON Schema support. Each tool has a separate schema. |
| Error stages, issue facts, JSON Pointers and parser positions | harness-cpp forwards structured diagnostics to the host and charges unknown key text against queue limits. Reflected handler and supplier decode failures use schemacpp's model-safe message policy. A thrown `std::exception` is reported as `ErrorStage::exception`, as `ToolSet::invoke` does. |
| UTF-8 validation | After checking the byte limit, harness-cpp calls `is_valid_utf8` on user text without encoding a temporary JSON string. |
| Duplicate detection | harness-cpp checks raw arguments before canonicalization. It uses `JsonErrorKind::duplicate_key` to redact the offending key without rescanning the text. |
| Conversation restore and tool results | `require_all_members` enforces the version-1 document shape even for defaulted fields. `canonicalize_json` normalizes embedded arguments and results during decoding. Tool dispatch parses handler results to bound nesting depth and canonicalize them. harness-cpp checks roles, block contents and resource limits. |
| Provider request encoding | Both adapters pass typed sampling numbers to `encode_into`. With `JsonSpelling::verbatim`, embedded schemas and tool inputs retain their bytes while numbers such as `temperature` keep their canonical spelling. |
| Checked defaults, normalization, aliases, adapters and additional containers | Applications can use these directly in reflected tools and answers. Default checking is opt-in because it can run application validators on omitted values. Provider inputs retain their established field names and unknown-field policy. |
| Tool catalogs, composition and result encoding | Pre-bound tools and tool sets already enter through `ToolRegistry::add`. harness-cpp keeps its own registration order, atomic batches, dynamic handlers, frozen turn snapshots and input-only manifest. |
| Patches, diffs and extension maps | Conversation history commits whole turns. There is no partial-update protocol or requirement to round-trip arbitrary provider fields. |
| Parser, reflection, validation and schema fixes | harness-cpp inherits these through the public codec and bindings. The C++23 kernel still links only the JSON core. Benchmark and CI changes upstream add no runtime dependency. |

See the [v0.12.0 guide](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md)
for supported model types, annotations and decoding policies.
