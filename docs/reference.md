# Reference

This page covers provider setup, practical limits, reflected tool signatures, and optional offline testing for `harness-cpp`. Core public types live in `namespace harnesscpp` and are available through `<harnesscpp/harnesscpp.hpp>`. Optional scripted-server helpers live in `namespace harnesscpp::testing` under `include/harnesscpp/testing/`.

## Providers and limits

Choose `AgentConfig::dialect` to match your server protocol. Every request streams over HTTP using server-sent events.

| Provider | Dialect | Example `base_url` | Endpoint path |
| --- | --- | --- | --- |
| Anthropic | `ProviderDialect::anthropic` | `https://api.anthropic.com` | `/v1/messages` |
| OpenAI | `ProviderDialect::openai_compatible` | `https://api.openai.com/v1` | `/v1/chat/completions` |
| Ollama, llama.cpp, vLLM | `ProviderDialect::openai_compatible` | `http://127.0.0.1:11434/v1` | `/v1/chat/completions` |

Supply either the origin or the full endpoint URL. For `openai_compatible`, a `base_url` ending in `/v1` resolves to `/v1/chat/completions`. The Responses API uses a different wire protocol and is not supported.

### Anthropic Messages

Set `dialect = ProviderDialect::anthropic` and supply a non-empty `api_key`. Keep `sampling.max_tokens` positive (default `4096`). Leave `sampling.temperature` and `sampling.top_p` unset when talking to current Claude models that reject setting both, and leave `sampling.seed` and `reasoning_mode = ReasoningMode::disabled` unset because they are OpenAI-compatible options.

Claude models may emit signed `thinking` and `redacted_thinking` blocks during a tool turn. The library preserves them in place across tool rounds within one `run()`, prunes thinking blocks that follow a tool call whose malformed arguments were replaced, and drops all thinking blocks when the run commits. While a run is active, intra-turn thinking is bounded separately by the bytes remaining in `limits.max_conversation_bytes` after committed history, `system_prompt`, and the user message.

### OpenAI-compatible Chat Completions

`ProviderDialect::openai_compatible` is the default dialect. Supply `api_key` when your server requires a `Bearer` token, and leave it empty for unauthenticated local servers. Setting `reasoning_mode = ReasoningMode::disabled` sends `"reasoning_effort":"none"`. `sampling.max_tokens` maps to `max_completion_tokens`, and `sampling.seed` is forwarded when set.

### Tool budgets, timeouts, TLS, and errors

- `max_tool_rounds` (default `8`) caps tool rounds per `run()`. `max_tool_calls_per_run` (default `32`) caps total calls across rounds. A batch exceeding the remaining call budget fails before any tool in that batch runs. Once the call budget is reached, the final follow-up request sends `tool_choice` set to `none` so the model answers with text.
- `AgentLimits` bounds SSE event size, HTTP response bytes, tool argument bytes, tool result bytes, and conversation bytes. Every limit must be positive.
- `TransportTimeouts` maps to blocking libcurl easy-handle options. `idle` uses `CURLOPT_LOW_SPEED_LIMIT` of 1 byte per second rounded up to whole seconds, so a peer trickling at least 1 byte per second stays alive unless `transfer` is also set. On libcurl builds without an asynchronous resolver, synchronous DNS lookup may exceed `connect` or `transfer`.
- `Agent::create()` checks the runtime libcurl library and requires version 7.84 or newer built with `CURL_VERSION_THREADSAFE` for thread-safe global initialization.
- `tls_verify_peer` defaults to `true`. Pass `ca_bundle_path` to trust a custom PEM CA bundle, or set `tls_verify_peer = false` only for local testing.
- `AgentConfig::api_key` is redacted from every error leaving `Agent::run()`. In prose fields such as `Error::message` and `Error::provider_message`, keys shorter than 8 bytes are replaced only on non-alphanumeric token boundaries so short local placeholders do not corrupt ordinary words. Provider request IDs are bounded to 256 safe ASCII characters with secret-bearing or unsafe IDs dropped. Use `harnesscpp::describe(error)` for a single-line sanitized diagnostic.

### Optional live smoke binary

The repository includes an optional on-demand smoke binary in [tests/e2e/live_smoke.cpp](../tests/e2e/live_smoke.cpp) driven by [scripts/test-e2e.sh](../scripts/test-e2e.sh). CTest and CI never run it.

```sh
HARNESSCPP_E2E_BASE_URL=http://127.0.0.1:11434/v1 \
HARNESSCPP_E2E_MODEL=qwen2.5:7b ./scripts/test-e2e.sh
```

Set `HARNESSCPP_E2E_DIALECT=anthropic` and `HARNESSCPP_E2E_API_KEY` to target Anthropic.

## Tool signatures and schema-cpp

Annotate free functions, static member functions, or functions inside a namespace with `[[= schemacpp::tool{"..."}]]` and register them with `ToolRegistry::add<^^entity>()`. Each `add()` call is atomic and rejects duplicate or invalid tool names without modifying the registry.

- Take `const harnesscpp::ToolCallContext&` as the first parameter if a tool needs `call_id`, `tool_name`, `round`, or `index`.
- Return any `schema-cpp`-encodable value, or return `schemacpp::Result<T>` to report a recoverable failure via `schemacpp::fail(model_message, host_detail)`. Only `model_message` is sent back to the model. Host details and thrown C++ exceptions never leave the process toward the model.
- Pass `schemacpp::SchemaMode::standard` (default), `compact`, or `strict` as the second template argument of `add()`. `strict` also sends `"strict":true` on the wire tool definition.
- Call `ToolRegistry::to_json()` to inspect the version-1 JSON manifest of registered tools offline.
- Tool arguments from the model are validated as canonical JSON objects with duplicate keys rejected at any depth. `std::vector<std::byte>` parameters and results travel as Base64 text, so size `max_tool_arguments_bytes` and `max_tool_result_bytes` accordingly.

Refer to the [schema-cpp v0.12.0 guide](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md) for supported C++ types and annotations. CMake resolves `schema-cpp` from parent-project targets first, then an installed `schema-cpp` package (`schema-cpp_DIR` or `CMAKE_PREFIX_PATH`), and finally fetches [v0.12.0](https://github.com/crybo-rybo/schema-cpp/releases/tag/v0.12.0) unless `HARNESSCPP_FETCH_SCHEMACPP=OFF` or `FETCHCONTENT_SOURCE_DIR_SCHEMA-CPP` is set.

## Optional scripted testing

`harness-cpp::testing` provides `harnesscpp::testing::ScriptedServer` in [include/harnesscpp/testing/scripted_server.hpp](../include/harnesscpp/testing/scripted_server.hpp) and SSE builders in [include/harnesscpp/testing/streams.hpp](../include/harnesscpp/testing/streams.hpp) for deterministic offline tests over loopback HTTP.

`HARNESSCPP_BUILD_TESTING_SUPPORT` defaults to `HARNESSCPP_BUILD_TESTS`. Normal consumers building with tests off do not build `harnesscpp_testing` or link `Threads`. Pass `-DHARNESSCPP_BUILD_TESTING_SUPPORT=ON` when installing if you want the optional component, then request it in CMake.

```cmake
find_package(harness-cpp 0.16 CONFIG REQUIRED COMPONENTS testing)
target_link_libraries(my_tests PRIVATE harness-cpp::testing)
```

See [tests/agent/agent_acceptance_tests.cpp](../tests/agent/agent_acceptance_tests.cpp) for complete offline loopback examples.
