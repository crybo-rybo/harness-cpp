# Configure a model provider

Choose a dialect by the HTTP endpoint your server exposes. The application
supplies the model identifier and credentials. harness-cpp sends streaming
requests and expects server-sent events.

| Provider | Example `base_url` | Request path | Authentication |
|---|---|---|---|
| Anthropic | `https://api.anthropic.com` | `/v1/messages` | Required API key |
| OpenAI | `https://api.openai.com/v1` | `/v1/chat/completions` | Bearer token |
| Ollama | `http://127.0.0.1:11434/v1` | `/v1/chat/completions` | Depends on server |
| llama.cpp or vLLM | `http://127.0.0.1:8080/v1` | `/v1/chat/completions` | Depends on server |

Use the actual port and model name configured on your server. A full endpoint
URL also works. With Anthropic, supply the origin or the full Messages URL.
With the OpenAI dialect, the library accepts a base URL ending in `/v1` and
implements a subset of Chat Completions. The Responses API uses a different
protocol.

## Anthropic Messages

Pass an API key and model ID from your application settings.

```cpp
harnesscpp::Config anthropic(std::string key, std::string model) {
    return {.base_url = "https://api.anthropic.com",
            .api_key = std::move(key),
            .model = std::move(model)};
}
```

`ProviderDialect::anthropic` is the default. Set a positive
`sampling.max_tokens` value (default 4096). Leave `sampling.temperature` and
`sampling.top_p` unset: current Claude models reject both.

### Prompt caching

Every tool round and every turn sends the whole conversation again. Set
`Config::prompt_caching` to `true` to ask Claude to cache it, so the next request reads
what it repeats at a tenth of the input price or less. What a request adds is written to
the cache for five minutes, at 1.25 times the input price.

Leave `Config::prompt_caching` at `false` (the default) if your prompts are rarely
followed up within five minutes, because you would otherwise pay for writes that nothing
reads, or when using an Anthropic-compatible endpoint that rejects a top-level
`cache_control`. `Harness::create()` rejects `prompt_caching = true` with
`ProviderDialect::openai_compatible`, whose servers cache on their own.

- Claude does not cache a prompt below a minimum size, which is 1024 to 4096 tokens
  depending on the model. That is no error and costs nothing extra.
- After a change to the system prompt, a tool or the answer type, the next request
  writes the conversation again. A plain turn after a typed one is such a change.
- The first request after `max_tool_calls_per_turn` is spent reads only the tools and
  the system prompt from the cache.

`Completion::usage` shows whether it pays off. `input_tokens` counts all input,
`cached_input_tokens` the part read from the cache, and `cache_write_input_tokens` the
part written to it.

### Reasoning

Current Claude models can reason before they answer or call a tool. harness-cpp sends
that reasoning back unchanged with each tool result and each correction of a typed
answer, so the model does not lose its thread within a turn. When the turn ends, the
reasoning is dropped. It is never shown to your application or saved with the
conversation, and the next turn starts without it. That turn therefore writes the
previous one to the cache again, from its first reasoning on.

While the turn runs, the reasoning is bounded separately up to the remaining
`ResourceLimits::max_conversation_bytes` budget, so it does not consume committed space
reserved for tool results or the final reply.

## OpenAI-compatible Chat Completions

```cpp
harnesscpp::Config chat(std::string url, std::string model, std::string key = {}) {
    return {.base_url = std::move(url),
            .api_key = std::move(key),
            .model = std::move(model),
            .dialect = harnesscpp::ProviderDialect::openai_compatible};
}

auto config = chat("http://127.0.0.1:11434/v1", "qwen2.5:7b");
auto harness = harnesscpp::Harness::create(config);
```

For authenticated endpoints, pass the API key as the third argument to `chat`.
The library adds the authorization header. Keep credentials out of source code.

Some OpenAI-compatible servers skip tool calls when a request includes
`response_format`. If you see this with Ollama, set `config.defer_answer_format = true`
before creating the Harness. A typed turn with tools then starts without the answer
format. When the model stops calling tools or reaches its call or round limit, the
Harness requests the typed answer without tools. The server must accept tool history
without tool definitions. Leave this off when your server supports both together.

## Check model and server capabilities

| Feature | Anthropic | OpenAI-compatible server |
|---|---|---|
| Tools | `tools` | `tools`, with streamed calls |
| Typed answers | `output_config.format`, from Claude Opus 4.5, Haiku 4.5 and Sonnet 4.6 on | `response_format` of type `json_schema` |
| Typed answers with tools | Both in every request | Together by default, or separately with `defer_answer_format` |
| `sampling.max_tokens` | `max_tokens` | `max_completion_tokens` |
| `max_tool_calls_per_turn` | `tool_choice` of type `none` | `tool_choice` set to `none` |
| Prompt caching | Opt-in (`Config::prompt_caching = true`), see [above](#prompt-caching) | Up to the server |
| `Usage::cached_input_tokens` | `cache_read_input_tokens` | `prompt_tokens_details.cached_tokens`, or zero without it |

1. Try `send_and_wait()` with an empty registry to check streaming text.
   `Harness::validate(config)` only checks local settings.
2. Register a tool and test a follow-up request with the tool result. Both the
   server and model must support streamed function calls and tool history.
3. For `ask<T>()`, the server must accept the format in the table. No tool support is
   needed unless you register tools. A server that ignores the format can still work:
   the library checks every answer against your C++ type, and a correction shows the
   model the schema. Ollama enforces the schema but does not show it to the model, so
   describe the answer in your message too.
4. For OpenAI's own strict mode, pass `schemacpp::SchemaMode::strict` (or set
   `ResponseFormat::strict = true` on a hand-written schema), which sends
   `"strict":true`. Otherwise `"strict"` is omitted, and the model can miss the schema
   and need a correction.
5. For a tool registered with `schemacpp::SchemaMode::strict`, the server must accept
   `"strict":true` on a tool. Claude and OpenAI hold the model to the schema. Another
   server may ignore the member or refuse the request. See
   [strict schemas](guide.md#have-the-provider-enforce-a-schema).
6. If you cap calls with `max_tool_calls_per_turn`, a follow-up can send `tool_choice`
   set to `none`. Confirm your endpoint accepts it.

If the server rejects a request, print `harnesscpp::describe(error)`. It includes the
server's own explanation, such as an unknown model name. `404 page not found` usually
means that `base_url` is wrong.

For slow local models, check `timeouts.idle`. If a reply is truncated, or a turn fails
because of the token limit, raise `sampling.max_tokens`. See
[Config](../include/harnesscpp/config.hpp) and the
[error guide](guide.md#handle-errors).

The optional [live smoke test](../scripts/test-e2e.sh) exercises typed answers,
streamed tool use and restored history. It makes real model requests.

```sh
HARNESSCPP_E2E_BASE_URL=http://127.0.0.1:11434/v1 \
HARNESSCPP_E2E_MODEL=qwen2.5:7b ./scripts/test-e2e.sh
```

For Anthropic, set `HARNESSCPP_E2E_DIALECT=anthropic` and provide
`HARNESSCPP_E2E_API_KEY` in the environment. Set `HARNESSCPP_E2E_PROMPT_CACHING=1`
to include cache control in the Anthropic smoke test. The tool turn prints cache usage
when the provider reports reads or writes. A short prompt may fall below the cache
minimum, so a successful run alone confirms only that the endpoint accepted the requests.
