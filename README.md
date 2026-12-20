# ![harnesscpp](docs/harnesscpp.svg)

<p align="center">
  <a href="https://github.com/crybo-rybo/harnesscpp/actions/workflows/ci.yml"><img src="https://github.com/crybo-rybo/harnesscpp/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <a href="https://github.com/crybo-rybo/harnesscpp/releases/latest"><img src="https://img.shields.io/github/v/release/crybo-rybo/harnesscpp?color=249cd6" alt="Latest release"></a>
  <a href="#installation"><img src="https://img.shields.io/badge/C%2B%2B-26-176da0" alt="C++26"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-14877e" alt="MIT license"></a>
</p>

**harnesscpp is a C++26 library for building LLM agents.**

- **Tool calling.** Register your C++ functions as tools. When the model asks
  to use one, harnesscpp calls it for you. You don't have to write a tool loop.
- **Structured outputs.** Get the model's answer as a validated C++ struct
  without parsing JSON yourself.
- **Streaming.** Show each part of a reply as it arrives.
- **Conversation history.** Resume a saved conversation when your app restarts.
- **Offline testing.** Test tool calls with scripted replies. You don't need an API key.

Connect to Anthropic or an OpenAI-compatible Chat Completions server.
Local options include Ollama, vLLM and llama.cpp.

[Quickstart](#quickstart-with-ollama) · [Install](#installation) ·
[Guide](docs/guide.md) · [Cookbook](docs/cookbook.md) ·
[Providers](docs/providers.md) · [Migrating from Scry](docs/migration.md)

## Let an LLM use your C++ functions

Your greenhouse app already reads a water sensor. To let users ask “How
much water is left?”, add a description to the function that reads it.

```cpp
[[= schemacpp::tool{"Read the available water in liters"}]]
double water_left() { return 5.0; }  // Replace with a sensor reading.
```

Register the function once on a [configured harness](#quickstart-with-ollama).
Then use `send_and_wait()` for each question.

```cpp
auto& tools = harness->tools();
const auto added = tools.add<^^water_left>();
if (!added) {
    std::cerr << added.error().message << '\n';
    return 1;
}

const std::string question = "How much water is left?";
const auto reply = harness->send_and_wait(*conversation, question);
if (!reply) {
    std::cerr << reply.error().message << '\n';
    return 1;
}
std::cout << reply->text << '\n';
```

Read the final answer from `reply->text`. If the model requests `water_left`,
harnesscpp runs the function and sends the reading back automatically.
You can [refuse a call before the function runs](docs/guide.md#refuse-or-limit-tool-calls).

You don't have to write a JSON schema for the tool.
[schemacpp](https://github.com/crybo-rybo/schemacpp) derives it from the
function signature using C++26 static reflection (P2996).

## Get the answer as a C++ struct

Your UI can use a Boolean to decide whether to show a low-water warning.
Define the fields you need in a struct. Leave off default initializers so
the model must supply both fields. Pass the type to `ask<T>()`.

```cpp
struct WateringPlan {
    bool enough_water;
    double liters_needed;
};

const std::string request =
    "How many liters in total do 3 beds need at 2 liters each? "
    "Is there enough water in the tank?";
const auto plan = harness->ask<WateringPlan>(*conversation, request);
if (!plan) {
    std::cerr << plan.error().message << '\n';
    return 1;
}

const WateringPlan& watering = plan->value;
if (!watering.enough_water) {
    std::cout << "Low water. You need " << watering.liters_needed
              << " liters in total.\n";
}
```

With five liters in the tank, the expected output is `Low water. You need 6 liters in total.`
You can also [request a struct without registering any tools](examples/typed_answer.cpp).

## Stream a reply in your main loop

Keep your UI responsive while you wait for the model. Start the request with
`send()`. Call `update()` each frame. The `on_text_delta` callback receives
each new piece of text.

```cpp
harnesscpp::TurnCallbacks callbacks;
callbacks.on_text_delta = [](std::string_view text) {
    std::cout << text << std::flush;
};

const std::string follow_up = "How much water should I add?";
auto turn = harness->send(*conversation, follow_up, std::move(callbacks));
if (!turn) {
    std::cerr << turn.error().message << '\n';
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

**Try it offline** first. Run a complete tool call without starting Ollama.
The test prints `passed` when the scripted server receives the tool result.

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

// Replace this fixed reading with a call to your weather service.
[[= schemacpp::tool{"Get the weather"}]] std::string weather(std::string city) {
  return city + ": 18C and sunny";
}

int main() {
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add<^^weather>();
  if (!added) {
    std::cerr << added.error().message << '\n';
    return 1;
  }

  // A local Ollama server: `ollama pull qwen2.5:7b`.
  harnesscpp::Config config{
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  };
  auto harness = harnesscpp::Harness::create(config, std::move(tools));
  if (!harness) {
    std::cerr << harness.error().message << '\n';
    return 1;
  }

  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    std::cerr << conversation.error().message << '\n';
    return 1;
  }

  const std::string question = "Do I need an umbrella in Oslo today?";
  const auto reply = harness->send_and_wait(*conversation, question);
  if (!reply) {
    std::cerr << reply.error().message << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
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
