# harness-cpp cookbook

The [examples](../examples/) are standalone programs. From a checkout, configure
once and build the ones you need. Set `CXX=g++` if that is your GCC 16.2+
executable.

```sh
cmake -S . -B build/demo -G Ninja -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/demo
```

## Inspect tool schemas without a model

[tools.cpp](../examples/tools.cpp) registers a shared greenhouse object. Its
annotated methods become tools. Its unannotated `tank()` method stays private to
the application. Run this to see the names, parameter constraints and defaults
the model receives.

```sh
./build/demo/examples/harnesscpp_tools_example --schemas
```

Use `tools.to_json()` to inspect your own registry before moving it into
`Harness::create`. Then use `harness->tools()` to access the live registry.

## Test a tool round trip in CI

```sh
./build/demo/examples/harnesscpp_scripted_testing_example
```

[testing_scripted.cpp](../examples/testing_scripted.cpp) queues an order lookup
and a final text reply on a loopback HTTP server. It checks the tool
call count and the second request body. Replace the scripted arguments with
an out-of-range value to test validation. Assert that your handler did not run
and that the next request contains an error.

Link `harness-cpp::testing` to use the server in your own tests. With an installed
package, request the `testing` component as shown in the [guide](guide.md#test-without-a-model).

## Bind tools from an MCP server (opt-in)

[examples/mcp/](../examples/mcp/) is a separate CMake project that discovers and
binds selected tools from an [mcp-in-cpp](https://github.com/crybo-rybo/mcp-in-cpp)
client with `mcp::bind_tools()`, registers them beside a local C++ tool via
`ToolRegistry::add()`, and verifies schemas, dispatch, and refusal offline with
`ScriptedServer`. See [Using MCP server tools](mcp.md) for build commands,
timeout configuration, and dependency pins.

## Get typed answers or stream into a UI

With Ollama serving `qwen2.5:7b` locally, try these independently.

```sh
./build/demo/examples/harnesscpp_typed_answer_example
./build/demo/examples/harnesscpp_main_loop_example
```

[typed_answer.cpp](../examples/typed_answer.cpp) uses `ask<Verdict>()` to
receive a Boolean and an explanation in one result. To use the same `Verdict`
in the [frame loop](../examples/main_loop.cpp), replace `harnesscpp::TurnCallbacks`
with `harnesscpp::AnswerCallbacks<Verdict>` and remove `on_text_delta`. Typed turns
deliver the validated answer through `on_finished`. Have it accept a
`harnesscpp::Result<harnesscpp::Answered<Verdict>>` and read `result->value`
only on success. Call `send<Verdict>()` and keep calling `update()` until the turn finishes.

## Install a CMake package

From a checkout, install the library and headers into a dedicated prefix.

```sh
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF -DHARNESSCPP_BUILD_EXAMPLES=OFF
cmake --build build/release
cmake --install build/release --prefix "$HOME/.local/harness-cpp"
```

After creating the `app` target in your project, link it to the imported target.

```cmake
find_package(harness-cpp 0.15 CONFIG REQUIRED)
target_link_libraries(app PRIVATE harness-cpp::harness-cpp)
```

Configure your project with `-DCMAKE_PREFIX_PATH="$HOME/.local/harness-cpp"`.
If schema-cpp was already installed elsewhere, include its prefix as well.
Set `HARNESSCPP_FETCH_SCHEMACPP=OFF` when building harness-cpp to require
an existing schema-cpp package or parent targets. Set
`HARNESSCPP_BUILD_TESTING_SUPPORT=OFF` to omit the scripted server.

Existing projects can still use `find_package(harnesscpp CONFIG REQUIRED)`,
`harnesscpp::harnesscpp` and `harnesscpp::testing`.
