# Migrating Scry to schemacpp 0.9

Scry previously pinned Scrydantic v0.8.0. The
[comparison through v0.9.0](https://github.com/crybo-rybo/schemacpp/compare/v0.8.0...v0.9.0)
includes v0.8.1. The [release notes](https://github.com/crybo-rybo/schemacpp/releases/tag/v0.9.0)
cover the upstream rename.

## Updating an application

- Replace `scrydantic::` with `schemacpp::`, including annotations, supplier
  specializations and public JSON types. Use `<schemacpp/schemacpp.hpp>` or
  the corresponding headers under `<schemacpp/>`. The Scry umbrella header
  still includes both APIs.
- Link `scry::scry` as before. Scry looks for `schemacpp::schemacpp` and
  `schemacpp::json`, then an installed `schemacpp` 0.9 package, then the
  pinned source. Set `SCRY_FETCH_SCHEMACPP=OFF` to require a local package or
  parent targets. Use `schemacpp_DIR` for a package or
  `FETCHCONTENT_SOURCE_DIR_SCHEMACPP` for a source checkout.
- Let `ToolRegistry::add` deduce the toolbox and handler types. If you
  supplied them explicitly, the new schema mode comes before those types.
  For example, use `tools.add(std::move(box))` for a standard schema or
  `tools.add<schemacpp::SchemaMode::compact>(std::move(box))` for a compact one.
- Rebuild Scry and its consumers together in a fresh build directory. The
  namespace, linked JSON library and layout of `scry::Error` changed.
  The conversation and tool manifest formats remain at version 1.
- Model calls with duplicate JSON keys now fail before dispatch. This includes
  escaped equivalents and nested objects. Saved version-1 conversations retain
  their existing last-value behavior.

## Integration review

| Upstream change | How Scry uses it |
|---|---|
| Protocol literals and bounded sequences | Fixed wire values live in the provider types. OpenAI chunks hold at most one choice inline and permit an empty usage chunk. The manifest version is a literal. |
| Compact schemas and tool bindings | [Tools and typed answers](guide.md#declare-tools) can share repeated definitions. Standard mode stays the default because providers differ in JSON Schema support. Each tool has a separate schema. |
| Error stages, issue facts, JSON Pointers and parser positions | Scry forwards structured diagnostics to the host and charges unknown key text against queue limits. Reflected handler and supplier decode failures use schemacpp's model-safe message policy. |
| Duplicate detection | Scry requests the check while the raw argument text is available. Canonical JSON already discards repeated names. Scry suppresses the offending key in protocol diagnostics. |
| Borrowed JSON iteration and reusable writers | Restoring a conversation walks borrowed message and block views. Provider encoders write directly into the request string with `encode_verbatim_into`. Stored payload bytes and canonical sampling numbers must survive unchanged. |
| Checked defaults, normalization, aliases, adapters and additional containers | Applications can use these directly in reflected tools and answers. Default checking is opt-in because it can run application validators on omitted values. Provider inputs retain their established field names and unknown-field policy. |
| Checked encoding and field visitation | Bound tools already validate results. Persistence still requires explicit fields even when public C++ members have initializers. It also enforces role and block rules. Checking defaults does not establish whether a key was present. |
| Tool catalogs, composition and result encoding | Pre-bound tools and tool sets already enter through `ToolRegistry::add`. Scry keeps its own registration order, atomic batches, dynamic handlers, frozen turn snapshots and input-only manifest. |
| Patches, diffs and extension maps | Conversation history commits whole turns. There is no partial-update protocol or requirement to round-trip arbitrary provider fields. |
| Parser, reflection, validation and schema fixes | Scry inherits these through the public codec and bindings. The C++23 kernel still links only the JSON core. Benchmark and CI changes upstream add no runtime dependency. |

See the [v0.9.0 guide](https://github.com/crybo-rybo/schemacpp/blob/v0.9.0/docs/guide.md)
for supported model types, annotations and decoding policies.
