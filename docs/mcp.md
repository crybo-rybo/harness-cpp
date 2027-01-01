# Using MCP server tools with harness-cpp

MCP integration is opt-in and lives outside `harness-cpp`'s default build and
installed package graph. It uses `mcp::bind_tools()` from `<mcp/bind_tools.hpp>`
in [mcp-in-cpp](https://github.com/crybo-rybo/mcp-in-cpp) (built on
`schema-cpp` 0.12) to turn selected MCP tools into a
`std::vector<schemacpp::BoundTool<>>`, which registers directly with
`harnesscpp::ToolRegistry::add()` alongside ordinary local C++ tools.

See [examples/mcp/](../examples/mcp/) for the standalone CMake project,
[mcp_tools.cpp](../examples/mcp/mcp_tools.cpp) for a runnable example, and
[mcp_integration_test.cpp](../examples/mcp/mcp_integration_test.cpp) for the
offline `ScriptedServer` verification test.

## Build and run the opt-in example

Default `harness-cpp` builds and `cmake --install` never fetch or link
`mcp-in-cpp`. Build the opt-in MCP example and offline test from the repository
root with GCC 16.2+, CMake 3.30+, libcurl 7.84+, and Ninja:

```sh
cmake -S examples/mcp -B build/mcp -G Ninja \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}"
cmake --build build/mcp --parallel 4
ctest --test-dir build/mcp --output-on-failure
```

### Selecting the mcp-in-cpp revision

[examples/mcp/CMakeLists.txt](../examples/mcp/CMakeLists.txt) requires an
`mcp-in-cpp` revision that uses `schema-cpp` 0.12 and provides
`<mcp/bind_tools.hpp>` (`crybo-rybo/mcp-in-cpp#52`). It resolves `mcp::mcp` in
this order:

1. A local checkout passed via `-DFETCHCONTENT_SOURCE_DIR_MCP-IN-CPP=/path/to/mcp-in-cpp`
   (use this when testing against an unreleased local checkout).
2. An installed `mcp-in-cpp` package (`>= 0.5`) found through `CMAKE_PREFIX_PATH`
   or `mcp-in-cpp_DIR`.
3. `FetchContent` at the immutable pin in `HARNESSCPP_MCP_IN_CPP_GIT_TAG`
   (currently flagged as pending until the `mcp-in-cpp#52` commit/release lands;
   you can also pass `-DHARNESSCPP_MCP_IN_CPP_GIT_TAG=<commit-sha>`).

Pass `-DHARNESSCPP_MCP_USE_INSTALLED=ON` (with `CMAKE_PREFIX_PATH` pointing at
your `harness-cpp` install prefix) to build against an installed `harness-cpp`
package with its `testing` component instead of the parent checkout.

### Running the example

```sh
# Print the merged ToolRegistry JSON manifest (local + selected MCP tools)
./build/mcp/harnesscpp_mcp_example --schemas

# Offline scripted round trip over an in-process MCP server
./build/mcp/harnesscpp_mcp_example

# Offline scripted round trip over a local stdio MCP subprocess (--serve)
./build/mcp/harnesscpp_mcp_example --stdio

# Live round trip against local Ollama (qwen2.5:7b)
./build/mcp/harnesscpp_mcp_example --live
```

## Connect a server and register tools

`mcp::bind_tools()` takes an existing `std::shared_ptr<mcp::Client>`, so
in-process, stdio subprocess, and Streamable HTTP connections all share the
same discovery, registration, and dispatch code:

```cpp
// In-process MCP server (must outlive the client and Harness):
auto opened = mcp::connect(server, client_options);

// Local stdio MCP subprocess:
auto opened = mcp::launch(
    mcp::Command{.command = "./my_mcp_server", .arguments = {"--serve"}},
    client_options);

// Streamable HTTP MCP endpoint (requires <mcp/http_client.hpp>, or
// <mcp/httplib_client.hpp> with cpp-httplib):
mcp::HttplibClient http;
auto opened = mcp::connect("http://127.0.0.1:8080/mcp", http, client_options);
```

Wrap the opened client in a `std::shared_ptr<mcp::Client>`, bind the tools you
want, and pass the batch to `ToolRegistry::add()`:

```cpp
auto client = std::make_shared<mcp::Client>(std::move(*opened));

auto mcp_tools = mcp::bind_tools(
    std::move(client),
    mcp::BindToolsOptions{
        .prefix = "store__",
        .allowlist = std::vector<std::string>{"lookup_item", "reserve_item"},
        .call_options = {.timeout = std::chrono::seconds{5}},
    });
if (!mcp_tools) {
  std::cerr << mcp_tools.error().message << '\n';
  return 1;
}

harnesscpp::ToolRegistry tools;
const auto added_local = tools.add<^^local_quote>();
const auto added_mcp = tools.add(std::move(*mcp_tools));
```

Each bound tool retains a shared reference to the `mcp::Client`, so the client
stays alive as long as the `ToolRegistry` or any in-flight turn's snapshot holds
those tools. For an in-process server (`mcp::connect(server, ...)`), keep the
`mcp::Server` alive until after the `Harness` is destroyed.

## Configure timeouts

`harnesscpp::Config::timeouts` applies only to the HTTP requests sent to the LLM
provider. Configure MCP timeouts separately on the MCP client and bind options:

- **`mcp::ClientOptions::timeout`** (default 60 seconds): bounds opening the
  server, discovery, and any call that does not set a per-call timeout.
- **`mcp::BindToolsOptions::call_options.timeout`**: overrides the timeout for
  `tools/list` during `mcp::bind_tools()` and for every `tools/call` made
  through the bound tools (for example, `std::chrono::seconds{5}`). Other
  `mcp::CallOptions` fields (`progress`, `stop`, `log_level`) are forwarded the
  same way.

## What the model sees

- **Names:** `BindToolsOptions::prefix` is prepended verbatim to each selected
  tool's server name (`"store__"` + `"lookup_item"` becomes
  `"store__lookup_item"`). When the model calls `"store__lookup_item"`, dispatch
  sends `"lookup_item"` to the MCP server. `TurnCallbacks::on_tool_request` and
  `TurnCallbacks::on_tool_call` observe the exposed, prefixed name.
- **Allowlist:** `BindToolsOptions::allowlist` matches original, unprefixed
  server names. Leaving it as `std::nullopt` binds every tool the server lists;
  an empty vector `{}` binds none. Empty, duplicate, or unknown tool names in
  the allowlist fail `mcp::bind_tools()` with `mcp::Fault::protocol`. Tools not
  in the allowlist are omitted from outgoing schemas and cannot be called.
  Selected tools keep the server's discovery order.
- **Descriptions and input schemas:** forwarded from the MCP server's
  `tools/list` response and compacted by `ToolRegistry` while preserving
  property order. Because pre-bound `schemacpp::BoundTool<>` values do not carry
  a `schemacpp::SchemaMode`, `ToolRegistry::add()` sends MCP tools without
  `"strict":true` and ignores `BoundTool::output_schema`.
- **Approval and refusal:** `TurnCallbacks::on_tool_request` runs before the
  bound handler executes. Returning a `harnesscpp::ToolRejection` sends the
  refusal text back to the model as a tool error (`is_error = true`) without
  sending `tools/call` to the MCP server.

## Supported result formats and errors

`harness-cpp` delivers JSON tool results to the model (reading a JSON string as
plain text and any other JSON value as JSON):

- **`structuredContent`:** when the MCP tool returns `structuredContent`, that
  JSON value is returned directly to the model (canonicalized by `harness-cpp`).
- **Text content:** when `structuredContent` is absent, text blocks from the MCP
  result (joined with `'\n'`) are encoded as a JSON string so the model receives
  the text faithfully.
- **Empty content:** a successful result with no `structuredContent` and empty
  `content` returns `{}`.
- **Non-text content (images, audio, resources):** when `structuredContent` is
  absent and a result contains only non-text blocks, `mcp::bind_tools()` returns
  an explicit text summary of the omitted block kinds (for example,
  `[non-text content omitted: image (image/png)]`) rather than dumping raw
  base64 payloads or URIs into the model's context.
- **Tool errors vs. client failures:** an MCP tool's own `isError` result is
  returned to the model as a tool error with its text (or `"the tool failed"` if
  it has no text) so the model can recover. Transport, timeout, cancellation,
  and protocol failures from `mcp::Client` fail the tool call with an empty
  `model_message` (so `harness-cpp` sends only a fixed generic error to the
  model) while keeping the host-side diagnostic in `ToolCall::error` for
  `on_tool_call`.

## Synchronous execution and the update thread

Like every tool registered in `ToolRegistry`, an MCP tool handler executes
**synchronously on the host thread inside `Harness::update()`** (including when
pumped by `send_and_wait()` or `ask()`).

- While an MCP `tools/call` is waiting on the server, `Harness::update()` does
  not return and callbacks for other turns on the same `Harness` wait.
- `UpdateOptions::time_budget` cannot interrupt an MCP call that has already
  started.
- Set short, explicit timeouts on `ClientOptions::timeout` and
  `BindToolsOptions::call_options.timeout` so an unresponsive server cannot
  stall your application thread indefinitely.

Non-blocking / asynchronous tool execution is tracked separately in
[issue #221](https://github.com/crybo-rybo/harness-cpp/issues/221).
