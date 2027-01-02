# ![harness-cpp](docs/harness-cpp.svg)

<p align="center">
  <a href="https://github.com/crybo-rybo/harness-cpp/actions/workflows/ci.yml"><img src="https://github.com/crybo-rybo/harness-cpp/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <a href="#build-and-install"><img src="https://img.shields.io/badge/C%2B%2B-26-176da0" alt="C++26"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-14877e" alt="MIT license"></a>
</p>

**harness-cpp is a synchronous C++26 library for LLM agents with reflected tool calling and inline text streaming.**

Annotate an ordinary C++ function with [schema-cpp](https://github.com/crybo-rybo/schema-cpp), register it on an `Agent`, and call `run()`. The library derives the tool schema with C++26 static reflection, sends streaming HTTP requests to an Anthropic or OpenAI-compatible server, runs requested tools on the calling thread, and returns the final reply.

[Quickstart](#quickstart) · [Offline test](#try-the-offline-tool-test) · [Streaming](#streaming-follow-up-and-reset) · [Build and install](#build-and-install) · [Reference](docs/reference.md) · [Migrating from v0.15.0](#migrating-from-v0150)

## Quickstart

This complete program is compiled as [examples/quickstart.cpp](examples/quickstart.cpp).

```cpp
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  auto agent = harnesscpp::Agent::create({
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  });
  if (!agent) {
    std::cerr << harnesscpp::describe(agent.error()) << '\n';
    return 1;
  }
  if (auto added = agent->tools().add<^^order_status>(); !added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  auto reply = agent->run("Where is order 1042?");
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
}
```

When the model calls `order_status`, harness-cpp validates the JSON arguments, runs `order_status(1042)` on the thread that called `run()`, sends the result back with the original call ID, and returns the final text in `reply->text`.

## Try the offline tool test

You can verify the reflected `order_status` loop from a local checkout without a live model server or API key. Building requires GCC 16.2 or newer, CMake 3.30 or newer, Ninja, and libcurl 7.84 or newer on Linux or macOS. Set `CXX` if your GCC 16 binary has a different name.

```sh
cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}"
cmake --build build/dev
ctest --test-dir build/dev --output-on-failure -R '^agent\.acceptance'
```

That runs the offline scripted loopback tests for direct text and the fragmented `order_status` tool round. Run the full offline test suite with `ctest --test-dir build/dev --output-on-failure` or `./scripts/test.sh`.

To run the quickstart binary against a local Ollama server, start Ollama, pull `qwen2.5:7b`, and execute `./build/dev/examples/harnesscpp_quickstart_example`.

## Streaming, follow-up, and reset

Pass a second callback argument to `run()` to receive assistant text deltas on the calling thread while each response streams in.

```cpp
const auto reply = agent->run("Where is order 1042?", [](std::string_view delta) {
  std::cout << delta << std::flush;
});
```

Each `Agent` owns one conversation history. A follow-up `run()` sends the committed exchange from earlier calls, and `agent->reset()` clears history while keeping the system prompt, model, and registered tools. Failure leaves committed history unchanged, though already-streamed text and tool side effects remain. See the complete program in [examples/streaming.cpp](examples/streaming.cpp).

## Build and install

To build [v0.16.0](https://github.com/crybo-rybo/harness-cpp/releases/tag/v0.16.0) from source, check out the `v0.16.0` tag and run the commands below.

By default, `HARNESSCPP_BUILD_TESTING_SUPPORT` matches `HARNESSCPP_BUILD_TESTS`, so setting `HARNESSCPP_BUILD_TESTS=OFF` omits the scripted-server testing component and its `Threads` dependency. Top-level examples remain enabled unless you also pass `-DHARNESSCPP_BUILD_EXAMPLES=OFF`.

### Install as a CMake package

```sh
cmake -S . -B build/install-tree -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/install-tree
cmake --install build/install-tree --prefix /path/to/prefix
```

Then find the installed package in your project with `-DCMAKE_PREFIX_PATH=/path/to/prefix`.

```cmake
find_package(harness-cpp 0.16 CONFIG REQUIRED)
target_link_libraries(app PRIVATE harness-cpp::harness-cpp)
```

### Use from a local checkout

A project can also add a local checkout directly through `add_subdirectory` or `FetchContent`. Pass `-DFETCHCONTENT_SOURCE_DIR_HARNESS-CPP=/absolute/path/to/checkout` when using `FetchContent`. Both `harness-cpp::harness-cpp` and `harnesscpp::harnesscpp` are provided as link targets, and `<harnesscpp/harnesscpp.hpp>` brings in the public headers and `schema-cpp`.

See [docs/reference.md](docs/reference.md) for provider configuration, tool signatures, error handling, limits, and the optional `harness-cpp::testing` scripted server.

## Migrating from v0.15.0

Version 0.16.0 introduces a breaking API change. Projects that rely on the asynchronous `send()` and `update()` runtime should stay on [v0.15.0](https://github.com/crybo-rybo/harness-cpp/releases/tag/v0.15.0).

- Replace `Harness`, `Config`, and `Conversation` with `Agent::create(AgentConfig)` and `Agent::run()`.
- Schedule `Agent::run()` on whichever application thread you choose. HTTP transfers, streaming callbacks, and tool handlers execute inline on that thread, and an `Agent` must not be accessed concurrently or mutated during a run.
- Expect no automatic retries or rollback of side effects. Committed history stays unchanged when a run fails, while external tool effects and streamed text deltas already delivered cannot be undone.
- The following v0.15.0 APIs and features were removed. `Harness`, `Conversation`, `Turn`, `TurnId`, `send()`, `update()`, `send_and_wait()`, `ask<T>()`, `ResponseFormat`, `Conversation::to_json()`, `Conversation::from_json()`, `Conversation::keep_last_turns()`, `on_tool_request`, automatic retries, cancellation, dynamic tools, stateful toolboxes, and Anthropic `prompt_caching`.

## Development checks

```sh
CXX=g++ ./scripts/test.sh
./scripts/format.sh --check
CXX=g++ ./scripts/lint.sh
```

[MIT license](LICENSE)
