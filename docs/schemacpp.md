# Using schemacpp with harnesscpp

Include `<harnesscpp/harnesscpp.hpp>` to use both libraries. Use `schemacpp::`
for annotations and JSON types. Use `harnesscpp::` to register tools and
send messages.

## Dependency setup

Link `harnesscpp::harnesscpp`. CMake looks for existing `schemacpp::schemacpp`
and `schemacpp::json` targets first. It then checks for an installed schemacpp
0.11 package. If neither is available, it fetches
[schemacpp v0.11.0](https://github.com/crybo-rybo/schemacpp/releases/tag/v0.11.0).

Both the build and the installed harnesscpp package request schemacpp 0.11.0.
schemacpp accepts compatible patches in the same minor series (0.11.x).
When upgrading, rebuild harnesscpp and your application together with the
matching schemacpp headers and compiled `schemacpp::json` library. If a parent
project supplies the targets, it must supply both from the same build.

- Set `schemacpp_DIR` to the directory containing the installed package configuration.
- Set `FETCHCONTENT_SOURCE_DIR_SCHEMACPP` to use a source checkout.
- Set `HARNESSCPP_FETCH_SCHEMACPP=OFF` to require an installed package or parent targets.

## Schema options

Use `tools.add(std::move(box))` for a standard schema. If your provider supports
local JSON Schema references, use
`tools.add<schemacpp::SchemaMode::compact>(std::move(box))` to share repeated
definitions. See the [tool guide](guide.md#declare-tools) for details.

## Integration details

| Feature | How harnesscpp uses it |
|---|---|
| Protocol literals and bounded sequences | Fixed wire values live in the provider types. OpenAI chunks hold at most one choice inline and permit an empty usage chunk. The manifest version is a literal. |
| Compact schemas and tool bindings | [Tools and typed answers](guide.md#declare-tools) can share repeated definitions. Standard mode stays the default because providers differ in JSON Schema support. Each tool has a separate schema. |
| Error stages, issue facts, JSON Pointers and parser positions | harnesscpp forwards structured diagnostics to the host and charges unknown key text against queue limits. Reflected handler and supplier decode failures use schemacpp's model-safe message policy. |
| UTF-8 validation | After checking the byte limit, harnesscpp calls `is_valid_utf8` on user text without encoding a temporary JSON string. |
| Duplicate detection | harnesscpp checks raw arguments before canonicalization. It uses `JsonErrorKind::duplicate_key` to redact the offending key without rescanning the text. |
| Conversation restore and tool results | `require_all_members` enforces the version-1 document shape even for defaulted fields. `canonicalize_json` normalizes embedded arguments and results during decoding. Tool dispatch uses the same option for handler results. harnesscpp checks roles, block contents and resource limits. |
| Provider request encoding | Both adapters pass typed sampling numbers to `encode_into`. With `JsonSpelling::verbatim`, embedded schemas and tool inputs retain their bytes while numbers such as `temperature` keep their canonical spelling. |
| Checked defaults, normalization, aliases, adapters and additional containers | Applications can use these directly in reflected tools and answers. Default checking is opt-in because it can run application validators on omitted values. Provider inputs retain their established field names and unknown-field policy. |
| Tool catalogs, composition and result encoding | Pre-bound tools and tool sets already enter through `ToolRegistry::add`. harnesscpp keeps its own registration order, atomic batches, dynamic handlers, frozen turn snapshots and input-only manifest. |
| Patches, diffs and extension maps | Conversation history commits whole turns. There is no partial-update protocol or requirement to round-trip arbitrary provider fields. |
| Parser, reflection, validation and schema fixes | harnesscpp inherits these through the public codec and bindings. The C++23 kernel still links only the JSON core. Benchmark and CI changes upstream add no runtime dependency. |

See the [v0.11.0 guide](https://github.com/crybo-rybo/schemacpp/blob/v0.11.0/docs/guide.md)
for supported model types, annotations and decoding policies.
