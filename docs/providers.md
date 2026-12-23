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
`sampling.max_tokens` value (default 1024).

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

## Check model and server capabilities

1. Try `send_and_wait()` with an empty registry to check streaming text.
   `Harness::validate(config)` only checks local settings.
2. Register a tool and test a follow-up request with the tool result. Both the
   server and model must support streamed function calls and tool history.
3. For `ask<T>()`, the server must support required tool choice (`any` for
   Anthropic or `required` for Chat Completions). A text-only response fails
   the turn. The library validates the answer against your C++ type.
4. For `schemacpp::SchemaMode::strict`, the server must accept `"strict":true` on
   a tool. Claude and OpenAI hold the model to the schema. Another server may
   ignore the member or refuse the request. See
   [strict schemas](guide.md#have-the-provider-enforce-a-schema).
5. If you cap calls with `max_tool_calls_per_turn`, an untyped follow-up
   can send `tool_choice` set to `none`. Confirm your endpoint accepts it.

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
`HARNESSCPP_E2E_API_KEY` in the environment.
