# ![harness-cpp](docs/harness-cpp.svg)

<p align="center">
  <a href="https://github.com/crybo-rybo/harness-cpp/actions/workflows/ci.yml"><img src="https://github.com/crybo-rybo/harness-cpp/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <a href="https://github.com/crybo-rybo/harness-cpp/releases/latest"><img src="https://img.shields.io/github/v/release/crybo-rybo/harness-cpp?color=249cd6" alt="Latest release"></a>
  <a href="#installation"><img src="https://img.shields.io/badge/C%2B%2B-26-176da0" alt="C++26"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-14877e" alt="MIT license"></a>
</p>

**harness-cpp is a C++26 library for building LLM agents.**

- **Tool calling.** Register your C++ functions as tools. When the model asks
  to use one, harness-cpp calls it for you. You don't have to write a tool loop.
- **Structured outputs.** Get the model's answer as a validated C++ struct
  without parsing JSON yourself.
- **Streaming.** Show each part of a reply as it arrives.
- **Conversation history.** Resume a saved conversation when your app restarts.
- **Offline testing.** Test tool calls with scripted replies. You don't need an API key.

Connect to Anthropic or an OpenAI-compatible Chat Completions server.
Local options include Ollama, vLLM and llama.cpp.

[Quickstart](#quickstart-with-ollama) · [Install](#installation) ·
[Guide](docs/guide.md) · [Cookbook](docs/cookbook.md) ·
[Providers](docs/providers.md)

The examples below use this checkout. If you install the pinned v0.14.0 release,
follow the [v0.14.0 examples](https://github.com/crybo-rybo/harness-cpp/tree/v0.14.0/examples).

## Let an LLM use your C++ functions

A customer asks, “Where is order 1042?” Your app already knows how to
look up an order. Add a description to make that function available as a tool.

```cpp
[[= schemacpp::tool{"Track an order"}]]
std::string order_status(int order_id) {
    if (order_id == 1042) {
        return "Out for delivery. Expected by 6 PM.";
    }
    return "Order not found.";
}
```

Register the function once on a [configured harness](examples/quickstart.cpp).

```cpp
auto& tools = harness->tools();
const auto added = tools.add<^^order_status>();
if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
}
```

Start a conversation. Tell the model when to use the tool.

```cpp
auto conversation = harnesscpp::Conversation::create({
    .system_prompt = "Use order_status to look up orders.",
});
```

Pass the customer's question to `send_and_wait()`.

```cpp
const std::string question = "Where is order 1042?";
const auto reply = harness->send_and_wait(conversation, question);
if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
}
std::cout << reply->text << '\n';
```

When the model requests the lookup, harness-cpp calls `order_status(1042)`
for you. It sends the result back to the model. You get the final answer
in `reply->text`.

> Order 1042 is out for delivery and should arrive by 6 PM.

You can [refuse a call before the function runs](docs/guide.md#refuse-or-limit-tool-calls).

You don't have to write a JSON schema for the tool.
[schema-cpp](https://github.com/crybo-rybo/schema-cpp) derives it from the
function signature using C++26 static reflection (P2996).

## Get the answer as a C++ struct

You can also fill in a support ticket from a customer's message.
Define the fields you want to extract. Leave off default initializers
to make both fields required.

```cpp
struct OrderInquiry {
    int order_id;
    std::string item;
};
```

Pass the type to `ask<T>()`. This example needs no order lookup.

```cpp
const std::string request =
    "Extract the order number and item from this message. "
    "'Where are the headphones I bought in order 1042?'";
const auto answer = harness->ask<OrderInquiry>(conversation, request);
if (!answer) {
    std::cerr << harnesscpp::describe(answer.error()) << '\n';
    return 1;
}

const OrderInquiry& inquiry = answer->value;
std::cout << inquiry.order_id << " - " << inquiry.item << '\n';
```

The expected output is `1042 - headphones`.
The struct's schema goes out through the provider's structured outputs. An answer
that still fails your type or its checks goes back to the model for correction.
See the [complete example of a typed answer](examples/typed_answer.cpp).

## Stream a reply in your main loop

Keep your UI responsive while you wait for the model. Start the request with
`send()`. Call `update()` each frame. The `on_text_delta` callback receives
each new piece of text.

```cpp
harnesscpp::TurnCallbacks callbacks;
callbacks.on_text_delta = [](std::string_view text) {
    std::cout << text << std::flush;
};

const std::string follow_up =
    "Write a short update for the customer. Order 1042 is due by 6 PM.";
auto turn = harness->send(conversation, follow_up, std::move(callbacks));
if (!turn) {
    std::cerr << harnesscpp::describe(turn.error()) << '\n';
    return 1;
}

harnesscpp::UpdateOptions options;
options.time_budget = std::chrono::milliseconds{2};

// Inside your frame loop
harness->update(options);
```

Tools and callbacks run on the thread where you call `update()`. Keep your
tools short so they don't stall a frame. The time budget cannot interrupt
a running tool.

See the [full frame loop](examples/main_loop.cpp) for error handling.
The [architecture guide](docs/architecture.md) explains the threading model.

## Choose an API

| Task | Entry point | Working example or guide |
|---|---|---|
| Wait for a text reply | `send_and_wait()` | [One tool and one question](examples/quickstart.cpp) |
| Get a validated C++ struct | `ask<T>()` or `send<T>()` | [Typed answers](examples/typed_answer.cpp) |
| Register functions or stateful objects | `ToolRegistry::add()` | [Stateful tools](examples/tools.cpp) |
| Stream into a game or UI | `send()` and `update()` | [Frame loop](examples/main_loop.cpp) |
| Give each conversation its own model and tools | `ConversationConfig` | [Several characters](docs/guide.md#run-several-characters) |
| Keep a long conversation short | `Conversation::keep_last_turns()` | [Limit the history](docs/guide.md#limit-the-history) |
| Approve or refuse a tool call | `on_tool_request` | [Tool controls](docs/guide.md#refuse-or-limit-tool-calls) |
| Save and restore history | `Conversation::to_json()` and `from_json()` | [Persistence](docs/guide.md#save-a-conversation) |
| Test without a model or API key | `testing::ScriptedServer` | [Scripted tool call](examples/testing_scripted.cpp) |
| Pass JSON records and receive bytes | `JsonObject`, `JsonArray`, `std::vector<std::byte>` | [Offline typed reply](examples/typed_payloads.cpp) |

## Quickstart with Ollama

From a checkout, build the examples with **GCC 16.2+**, **CMake 3.30+**,
**libcurl 7.84+** and Ninja on Linux or macOS. Set `CXX` to your GCC executable
if it has a different name.

```sh
cmake -S . -B build/quickstart -G Ninja -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/quickstart --target harnesscpp_quickstart_example harnesscpp_scripted_testing_example
```

**Try it offline** first. Run a complete tool call without starting Ollama.
The test prints `passed` when the scripted server receives the tool result.

```sh
./build/quickstart/examples/harnesscpp_scripted_testing_example
```

The [offline batch example](docs/guide.md#process-json-records-and-receive-bytes)
shows how the model can correct a rejected tool call and decode a typed reply
with a two-byte receipt.

For a live reply, start Ollama locally, then run the following commands.
The [complete example](examples/quickstart.cpp) uses a sample order.
You can try it without a database.

```sh
ollama pull qwen2.5:7b
./build/quickstart/examples/harnesscpp_quickstart_example
```

## Installation

The public API requires GCC 16.2+ for reflection, CMake 3.30+ and libcurl 7.84+.
The CMake target supplies the compiler flags and the
[schema-cpp 0.12.0](https://github.com/crybo-rybo/schema-cpp/releases/tag/v0.12.0)
dependency. See [dependency setup](docs/schemacpp.md#dependency-setup) for
installed packages.

To fetch the latest release, add this after defining your `app` target.

```cmake
include(FetchContent)
FetchContent_Declare(
  harness-cpp
  GIT_REPOSITORY https://github.com/crybo-rybo/harness-cpp.git
  GIT_TAG v0.14.0
)
FetchContent_MakeAvailable(harness-cpp)
target_link_libraries(app PRIVATE harnesscpp::harnesscpp)
```

The `v0.14.0` release predates the rename and uses `harnesscpp::harnesscpp`.
On `main`, you can link `harness-cpp::harness-cpp` instead. Both use
`#include <harnesscpp/harnesscpp.hpp>` and the `harnesscpp` namespace.

To try a checkout directly, configure your application
with `-DFETCHCONTENT_SOURCE_DIR_HARNESS-CPP=/absolute/path/to/checkout`.

Prefer an installed package? See [installing with CMake](docs/cookbook.md#install-a-cmake-package).
Minor releases before 1.0 may change the API.

## Providers

| Service | Protocol | `ProviderDialect` |
|---|---|---|
| Anthropic | Messages | `anthropic` (default) |
| OpenAI | Chat Completions | `openai_compatible` |
| Ollama, llama.cpp, vLLM | OpenAI-compatible Chat Completions | `openai_compatible` |

Check [provider configuration](docs/providers.md) for base URLs, credentials and
what tools and typed answers need from a server.

## Development and reference

```sh
./scripts/test.sh            # Also supports PRESET=asan and PRESET=tsan
./scripts/format.sh --check
./scripts/lint.sh
doxygen docs/Doxyfile        # Optional HTML reference in build/api/html/index.html
```

Set `CXX` if your compiler is named differently from `g++-16`.
Browse the [public headers](include/harnesscpp/), [task guide](docs/guide.md)
or [documentation index for coding agents](llms.txt).

[MIT license](LICENSE)
