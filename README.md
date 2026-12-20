# ![harnesscpp](docs/harnesscpp.svg)

[![CI](https://github.com/crybo-rybo/harnesscpp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/crybo-rybo/harnesscpp/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/crybo-rybo/harnesscpp?color=249cd6)](https://github.com/crybo-rybo/harnesscpp/releases/latest)
[![C++26](https://img.shields.io/badge/C%2B%2B-26-176da0)](#installation)
[![MIT license](https://img.shields.io/badge/license-MIT-14877e)](LICENSE)

**harnesscpp is a C++26 library for building LLM agents.**

- **Tool calling.** Register your C++ functions as tools. When the model
  requests a tool, harnesscpp calls the function for you. It sends the result
  back to the model automatically.
- **Structured outputs.** Use `ask<T>()` to get the model's final answer as a
  validated C++ struct.
- **Streaming.** Receive text as it arrives in your application's main loop.
- **Conversation history.** Save a conversation and resume it later.

Connect to Anthropic or an OpenAI-compatible Chat Completions server.
Local options include Ollama, vLLM and llama.cpp.

[Quickstart](#quickstart-with-ollama) · [Install](#installation) ·
[Guide](docs/guide.md) · [Cookbook](docs/cookbook.md) ·
[Providers](docs/providers.md) · [Migrating from Scry](docs/migration.md)

## Run C++ tools automatically

A greenhouse controller can read the water level in a tank. Annotate the
function so the model knows what it does.

```cpp
[[= schemacpp::tool{"Read the available water in liters"}]]
double water_left() { return 5.0; }  // Replace with a sensor reading.
```

Register the function on a [configured harness](#quickstart-with-ollama).
[schemacpp](https://github.com/crybo-rybo/schemacpp) generates the tool's
JSON schema from the function signature using C++26 static reflection (P2996).

```cpp
auto added = harness->tools().add<^^water_left>();
if (!added) {
    std::cerr << added.error().message << '\n';
    return 1;
}

auto reply = harness->send_and_wait(*conversation, "How much water is left?");
if (!reply) {
    std::cerr << reply.error().message << '\n';
    return 1;
}
std::cout << reply->text << '\n';
```

When the model requests `water_left`, harnesscpp checks the arguments.
It runs the function on your application thread and sends the reading back
to the model. If the model requests another tool, harnesscpp repeats the
process. `send_and_wait()` returns the final text reply.

You can [refuse a call before the function runs](docs/guide.md#refuse-or-limit-tool-calls).

## Get a structured answer

Use `ask<T>()` when your code needs specific fields from the final answer.
Here the model uses the previous reading to make a watering plan.

```cpp
struct WateringPlan {
    bool enough_water{};
    double liters_needed{};
};

auto plan = harness->ask<WateringPlan>(
    *conversation, "Can I give 3 beds 2 liters each with the water left in the tank?");
if (!plan) {
    std::cerr << plan.error().message << '\n';
    return 1;
}
std::cout << std::boolalpha << plan->value.enough_water;  // expected: false
```

harnesscpp validates the fields and their types against `WateringPlan`.
Your code can read the result directly from `plan->value`.
You can also [request a struct without registering any tools](examples/typed_answer.cpp).

## Stream a reply in your main loop

Call `send()` once to start a turn. A worker thread handles network I/O.
Call `update()` each frame to deliver new text to `on_text_delta`.
Tools and callbacks run on the thread that calls `update()`.

```cpp
auto turn = harness->send(*conversation, "How much water should I add?", {
    .on_text_delta = [](std::string_view text) { std::cout << text; },
});
if (!turn) {
    std::cerr << turn.error().message << '\n';
    return 1;
}

// Inside your frame loop
harness->update({.time_budget = std::chrono::milliseconds{2}});
```

The time budget cannot interrupt a running tool.
The [full example](examples/main_loop.cpp) shows how to handle completion
and errors. See [how a turn works](docs/architecture.md) for more on threading.

## Choose an API

| Task | Entry point | Working example or guide |
|---|---|---|
| Wait for a text reply | `send_and_wait()` | [One tool and one question](examples/quickstart.cpp) |
| Get a validated C++ struct | `ask<T>()` or `send<T>()` | [Typed answers](examples/typed_answer.cpp) |
| Register functions or stateful objects | `ToolRegistry::add()` | [Greenhouse controls](examples/tools.cpp) |
| Stream into a game or UI | `send()` and `update()` | [Frame loop](examples/main_loop.cpp) |
| Approve or refuse a tool call | `on_tool_request` | [Tool controls](docs/guide.md#refuse-or-limit-tool-calls) |
| Save and restore history | `Conversation::to_json()` and `from_json()` | [Persistence](docs/guide.md#save-a-conversation) |
| Test without a model or API key | `testing::ScriptedServer` | [Scripted tool call](examples/testing_scripted.cpp) |

## Quickstart with Ollama

From a checkout, build the examples with **GCC 16.2+**, **CMake 3.30+**,
**libcurl 7.84+** and Ninja on Linux or macOS. Set `CXX` to your GCC executable
if it has a different name.

```sh
cmake -S . -B build/quickstart -G Ninja -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/quickstart --target harnesscpp_quickstart_example harnesscpp_scripted_testing_example
```

**Try it offline** first. The scripted example checks that harnesscpp called
the tool. It also checks that the next request contains the tool's result.
It prints `passed` on success.

```sh
./build/quickstart/examples/harnesscpp_scripted_testing_example
```

For a live reply, start Ollama locally, then run the following commands.
The weather tool returns a fixed reading so you can try it without a weather API.

```sh
ollama pull qwen2.5:7b
./build/quickstart/examples/harnesscpp_quickstart_example
```

Here is the complete [quickstart.cpp](examples/quickstart.cpp).

<!-- examples/quickstart.cpp -->
```cpp
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>
#include <utility>

// Any annotated function can be a tool. Reflection generates its JSON schema,
// argument decoder, and result encoder from the signature.
[[= schemacpp::tool{"Get the current weather in a city"}]] std::string
    weather(std::string city) {
  return city + ": 18C and sunny";
}

int main() {
  harnesscpp::ToolRegistry tools;
  if (auto added = tools.add<^^weather>(); !added) {
    std::cerr << added.error().message << '\n';
    return 1;
  }

  // A local Ollama server: `ollama pull qwen2.5:7b`.
  auto harness = harnesscpp::Harness::create(
      {.base_url = "http://127.0.0.1:11434/v1",
       .model = "qwen2.5:7b",
       .dialect = harnesscpp::ProviderDialect::openai_compatible},
      std::move(tools));
  auto conversation = harnesscpp::Conversation::create();
  if (!harness || !conversation) {
    std::cerr << (harness ? conversation.error() : harness.error()).message << '\n';
    return 1;
  }

  auto reply =
      harness->send_and_wait(*conversation, "Do I need an umbrella in Oslo today?");
  std::cout << (reply ? reply->text : reply.error().message) << '\n';
}
```

## Installation

The public API requires GCC 16.2+ for reflection, CMake 3.30+ and libcurl 7.84+.
The CMake target supplies the compiler flags and
[schemacpp 0.10](https://github.com/crybo-rybo/schemacpp/releases/tag/v0.10.0).

Add this to your CMake project after defining the `app` target.

```cmake
include(FetchContent)
FetchContent_Declare(
  harnesscpp
  GIT_REPOSITORY https://github.com/crybo-rybo/harnesscpp.git
  GIT_TAG v0.13.0
)
FetchContent_MakeAvailable(harnesscpp)
target_link_libraries(app PRIVATE harnesscpp::harnesscpp)
```

Include `<harnesscpp/harnesscpp.hpp>` in your application.
To try a checkout directly, configure your application
with `-DFETCHCONTENT_SOURCE_DIR_HARNESSCPP=/absolute/path/to/checkout`.

Prefer an installed package? See [installing with CMake](docs/cookbook.md#install-a-cmake-package).
Minor releases before 1.0 may change the API.

## Providers

| Service | Protocol | `ProviderDialect` |
|---|---|---|
| Anthropic | Messages | `anthropic` (default) |
| OpenAI | Chat Completions | `openai_compatible` |
| Ollama, llama.cpp, vLLM | OpenAI-compatible Chat Completions | `openai_compatible` |

Check [provider configuration](docs/providers.md) for base URLs, credentials and
the tool support required by typed answers.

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
