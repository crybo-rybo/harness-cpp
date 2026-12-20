# Migrating harnesscpp to schemacpp 0.10

harnesscpp requires [schemacpp v0.10.0](https://github.com/crybo-rybo/schemacpp/releases/tag/v0.10.0).
If you use Scry with schemacpp 0.9, also follow the [rename guide](migration.md).
The [changes since 0.9](https://github.com/crybo-rybo/schemacpp/compare/v0.9.0...v0.10.0)
let harnesscpp use the codec for strict conversation restore, tool result normalization
and request encoding without changing the saved format.

For applications coming from Scrydantic v0.8.0, the
[comparison through v0.9.0](https://github.com/crybo-rybo/schemacpp/compare/v0.8.0...v0.9.0)
includes v0.8.1 and the project rename.

## Updating an application

- Replace `scrydantic::` with `schemacpp::`, including annotations, supplier
  specializations and public JSON types. Use `<schemacpp/schemacpp.hpp>` or
  the corresponding headers under `<schemacpp/>`. The harnesscpp umbrella header
  still includes both APIs.
- Link `harnesscpp::harnesscpp`. harnesscpp looks for `schemacpp::schemacpp` and
  `schemacpp::json`, then an installed `schemacpp` 0.10 package, then the
  pinned source. Set `HARNESSCPP_FETCH_SCHEMACPP=OFF` to require a local package or
  parent targets. Use `schemacpp_DIR` for a package or
  `FETCHCONTENT_SOURCE_DIR_SCHEMACPP` for a source checkout.
- Let `ToolRegistry::add` deduce the toolbox and handler types. If you
  supplied them explicitly, the new schema mode comes before those types.
  For example, use `tools.add(std::move(box))` for a standard schema or
  `tools.add<schemacpp::SchemaMode::compact>(std::move(box))` for a compact one.
- Rebuild harnesscpp and its consumers together in a fresh build directory. The
  namespace, linked JSON library and layout of `harnesscpp::Error` changed.
  The conversation and tool manifest formats remain at version 1.
- Model calls with duplicate JSON keys now fail before dispatch. This includes
  escaped equivalents and nested objects. Saved version-1 conversations retain
  their existing last-value behavior.

## Integration review

| Upstream change | How harnesscpp uses it |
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

See the [v0.10.0 guide](https://github.com/crybo-rybo/schemacpp/blob/v0.10.0/docs/guide.md)
for supported model types, annotations and decoding policies.
