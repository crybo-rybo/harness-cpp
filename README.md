# ![harnesscpp](docs/harnesscpp.svg)

[![CI](https://github.com/crybo-rybo/scry/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/crybo-rybo/scry/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/crybo-rybo/scry?color=249cd6)](https://github.com/crybo-rybo/scry/releases/latest)
[![C++26](https://img.shields.io/badge/C%2B%2B-26-176da0)](#installation)
[![MIT license](https://img.shields.io/badge/license-MIT-14877e)](LICENSE)

**harnesscpp is a C++26 LLM and agent runtime for function calling, structured
outputs and streaming.** Give a model access to selected C++ functions and get
a validated struct back. Your application keeps control of its main loop.

Connect to Anthropic or an OpenAI-compatible Chat Completions server, including
Ollama, vLLM and llama.cpp. The model runs on the server, locally or remotely.

[Quickstart](#quickstart-with-ollama) · [Install](#installation) ·
[Guide](docs/guide.md) · [Cookbook](docs/cookbook.md) ·
[Providers](docs/providers.md) · [Migrating from Scry](docs/migration.md)

## From a C++ function to a typed answer

Suppose a greenhouse controller already knows how much water is left in its
tank. Expose that reading to the model with one annotation.

```cpp
[[= schemacpp::tool{"Read the available water in liters"}]]
double water_left() { return 5.0; }  // Replace with a sensor reading.
```

Register the function on a [configured harness](#quickstart-with-ollama). Define the answer you want as a
struct and ask the model to use the reading.

```cpp
struct WateringPlan {
    bool enough_water{};
    double liters_needed{};
};

auto added = harness->tools().add<^^water_left>();
if (!added) {
    std::cerr << added.error().message << '\n';
    return 1;
}

auto plan = harness->ask<WateringPlan>(
    *conversation, "Check the tank. Can I give 3 beds 2 liters each?");
if (!plan) {
    std::cerr << plan.error().message << '\n';
    return 1;
}
std::cout << std::boolalpha << plan->value.enough_water;  // expected: false
```

[schemacpp](https://github.com/crybo-rybo/schemacpp) uses C++26 static reflection
(P2996) to generate JSON schemas and codecs. **harnesscpp runs the agent loop.**
It validates tool arguments, invokes your functions, sends results back to the
model and validates the final answer. You can [reject calls or limit the number
of rounds](docs/guide.md#refuse-or-limit-tool-calls).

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

### Streaming in an existing main loop

Call `send()` once. Network I/O runs on a worker thread. Each frame, call
`update()` on your application thread to deliver text and run tools there.

```cpp
auto turn = harness->send(*conversation, "How is the player doing?", {
    .on_text_delta = [](std::string_view text) { std::cout << text; },
});
if (!turn) {
    std::cerr << turn.error().message << '\n';
    return 1;
}

// Inside your frame loop
harness->update({.time_budget = std::chrono::milliseconds{2}});
```

The budget is soft. A running tool can take longer. The [full example](examples/main_loop.cpp)
also handles completion and errors. See [how a turn works](docs/architecture.md)
for threading, cancellation and history.

## Quickstart with Ollama

From a checkout, build the examples with **GCC 16.2+**, **CMake 3.30+**,
**libcurl 7.84+** and Ninja on Linux or macOS. Set `CXX` to your GCC executable
if it has a different name.

```sh
cmake -S . -B build/quickstart -G Ninja -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/quickstart --target harnesscpp_quickstart_example harnesscpp_scripted_testing_example
```

**Try it offline** first. The scripted example checks that the tool ran and
the next request contained its result. It prints `passed` on success.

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

Add this after defining your application target. The repository is still hosted
at `crybo-rybo/scry`. The Scry v0.12.0 release uses the old API.

```cmake
include(FetchContent)
FetchContent_Declare(
  harnesscpp
  GIT_REPOSITORY https://github.com/crybo-rybo/scry.git
  GIT_TAG main
)
FetchContent_MakeAvailable(harnesscpp)
target_link_libraries(app PRIVATE harnesscpp::harnesscpp)
```

Include `<harnesscpp/harnesscpp.hpp>`. For reproducible builds pin a commit
containing the rename. To try a checkout directly, configure your application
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
