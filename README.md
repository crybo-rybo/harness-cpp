# ![harness.cpp](docs/harness.cpp.svg)

<p align="center">
  <a href="https://github.com/crybo-rybo/harness.cpp/actions/workflows/ci.yml"><img src="https://github.com/crybo-rybo/harness.cpp/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <a href="#build-and-install"><img src="https://img.shields.io/badge/C%2B%2B-26-176da0" alt="C++26"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-14877e" alt="MIT license"></a>
</p>

**harness.cpp is a synchronous C++26 library for LLM agents with reflected tool calling and inline text streaming.**

Annotate an ordinary C++ function with [schema-cpp](https://github.com/crybo-rybo/schema-cpp), register it on an `Agent`, and call `run()`. The library derives the tool schema with C++26 static reflection, sends streaming HTTP requests to an Anthropic or OpenAI-compatible server, runs requested tools on the calling thread, and returns the final reply.

[Quickstart](#quickstart) · [Offline test](#try-the-offline-tool-test) · [Streaming](#streaming-follow-up-and-reset) · [Build and install](#build-and-install) · [Reference](docs/reference.md) · [Migration](#migrating-from-v0170)

## Quickstart

This complete program is compiled as [examples/quickstart.cpp](examples/quickstart.cpp).

```cpp
#include <harness/harness.hpp>
#include <iostream>
#include <string>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  auto agent = harness::Agent::create({
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harness::ProviderDialect::openai_compatible,
  });
  if (!agent) {
    std::cerr << harness::describe(agent.error()) << '\n';
    return 1;
  }
  if (auto added = agent->tools().add<^^order_status>(); !added) {
    std::cerr << harness::describe(added.error()) << '\n';
    return 1;
  }

  auto reply = agent->run("Where is order 1042?");
  if (!reply) {
    std::cerr << harness::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
}
```

When the model calls `order_status`, harness.cpp validates the JSON arguments, runs `order_status(1042)` on the thread that called `run()`, sends the result back with the original call ID, and returns the final text in `reply->text`.

## Try the offline tool test

You can verify the reflected `order_status` loop from a local checkout without a live model server or API key. Building requires GCC 16.2 or newer, CMake 3.30 or newer, Ninja, and libcurl 7.84 or newer on Linux or macOS. Set `CXX` if your GCC 16 binary has a different name.

```sh
cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}"
cmake --build build/dev
ctest --test-dir build/dev --output-on-failure -R '^agent\.acceptance'
```

That runs the offline scripted loopback tests for direct text and the fragmented `order_status` tool round. Run the full offline test suite with `ctest --test-dir build/dev --output-on-failure` or `./scripts/test.sh`.

To run the quickstart binary against a local Ollama server, start Ollama, pull `qwen2.5:7b`, and execute `./build/dev/examples/harness_quickstart_example`.

## Streaming, follow-up, and reset

Pass a second callback argument to `run()` to receive assistant text deltas on the calling thread while each response streams in.

```cpp
const auto reply = agent->run("Where is order 1042?", [](std::string_view delta) {
  std::cout << delta << std::flush;
});
```

Each `Agent` owns one conversation history. A follow-up `run()` sends the committed exchange from earlier calls, and `agent->reset()` clears history while keeping the system prompt, model, and registered tools. Failure leaves committed history unchanged, though already-streamed text and tool side effects remain. See the complete program in [examples/streaming.cpp](examples/streaming.cpp).

## Build and install

Top-level builds enable tests and examples by default. Use `-DHARNESS_BUILD_TESTS=OFF` to skip the offline suite and its dependencies, and `-DHARNESS_BUILD_EXAMPLES=OFF` to skip the examples. Both default to off when another project adds harness.cpp as a dependency. Only the production library and its public headers are packaged in either case.

### Install as a CMake package

```sh
cmake -S . -B build/install-tree -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" -DHARNESS_BUILD_TESTS=OFF
cmake --build build/install-tree
cmake --install build/install-tree --prefix /path/to/prefix
```

Then find the installed package in your project with `-DCMAKE_PREFIX_PATH=/path/to/prefix`.

```cmake
find_package(harness 0.17 CONFIG REQUIRED)
target_link_libraries(app PRIVATE harness::harness)
```

### Use from a local checkout

A project can also add a local checkout directly through `add_subdirectory` or `FetchContent`. Pass `-DFETCHCONTENT_SOURCE_DIR_HARNESS=/absolute/path/to/checkout` when using `FetchContent`. Link `harness::harness`, and include `<harness/harness.hpp>` for the public headers and `schema-cpp`.

See [docs/reference.md](docs/reference.md) for provider configuration, tool signatures, error handling, and limits.

## Migrating from v0.17.0

This checkout removes the optional `harness::testing` library. Remove `COMPONENTS testing` from `find_package` and link only `harness::harness`. If your tests used the scripted server or stream builders, provide your own fixtures and point `AgentConfig::base_url` at a local HTTP server, or stay on [v0.17.0](https://github.com/crybo-rybo/harness.cpp/releases/tag/v0.17.0) while you migrate. Install to a clean prefix to avoid stale testing headers and archives.

## Migrating from v0.16.0

Version 0.17.0 renames the package, headers, namespace, and build options from [v0.16.0](https://github.com/crybo-rybo/harness.cpp/releases/tag/v0.16.0) with no runtime behavior changes and no compatibility aliases. Rebuild your project in a fresh build directory so stale cached options are cleared.

- Replace `#include <harnesscpp/harnesscpp.hpp>` and `<harnesscpp/...>` with `#include <harness/harness.hpp>` and `<harness/...>` (including `<harness/version.hpp>`).
- Replace namespace `harnesscpp::` with `harness::` and version macros `HARNESSCPP_*` with `HARNESS_*`.
- Replace `find_package(harness-cpp 0.16 ...)` and `harness-cpp::harness-cpp` or `harnesscpp::harnesscpp` with `find_package(harness 0.17 CONFIG REQUIRED)` and `harness::harness`.
- Rename CMake options `HARNESSCPP_*` to `HARNESS_*` and smoke test environment variables `HARNESSCPP_E2E_*` to `HARNESS_E2E_*`.
- If your project still uses the asynchronous `send()` and `update()` runtime, stay on [v0.15.0](https://github.com/crybo-rybo/harness.cpp/releases/tag/v0.15.0).

## Development checks

```sh
CXX=g++ ./scripts/test.sh
./scripts/format.sh --check
CXX=g++ ./scripts/lint.sh
```

[MIT license](LICENSE)
