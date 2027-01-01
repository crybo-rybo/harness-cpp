# Use selected MCP tools alongside C++ functions

The [example](../examples/mcp/mcp_tools.cpp) connects to a store, discovers
its tools and adds two of them to the same `ToolRegistry` as a local pickup
function. Only the provider replies are scripted. The MCP server runs in
process or as a local stdio child.

## Build and run

From the repository root, use GCC 16.2 or newer, CMake 3.30 or newer, Ninja
and libcurl 7.84 or newer. Set `CXX` before configuring if GCC 16.2 is not
your default compiler.

```sh
cmake -S examples/mcp -B build/mcp-example -G Ninja
cmake --build build/mcp-example --parallel 4
ctest --test-dir build/mcp-example --output-on-failure
./build/mcp-example/mcp_tools
./build/mcp-example/mcp_tools --stdio
```

The standalone [CMake project](../examples/mcp/CMakeLists.txt) fetches
[mcp-in-cpp v0.6.0](https://github.com/crybo-rybo/mcp-in-cpp/releases/tag/v0.6.0)
and shares harness-cpp's schema-cpp 0.12 dependency. To try a later release,
change `GIT_TAG` there. The default harness build and installed package have no
MCP dependency. After the build, both tests run offline without credentials.
Launching a subprocess requires POSIX.

## Connect your server

Use the same `run` function with any open client. It checks the connection,
calls `mcp::bind_tools` and checks both registrations before creating the
harness. Choose the connection that fits your host.

| Transport | Open the client |
| --- | --- |
| In process | `mcp::connect(server, options)` |
| Stdio | `mcp::launch({.command = "./store-server"}, options)` |
| Streamable HTTP | `mcp::connect("http://127.0.0.1:8080/mcp", http, options)` |

For HTTP, supply an `mcp::HttpClient`, such as `mcp::HttplibClient http;` from
`<mcp/httplib_client.hpp>` with cpp-httplib. Bound handlers retain the shared
MCP client. Keep a borrowed server or HTTP adapter alive until the last
handler and client are gone.

The allowlist uses server names. The model sees `store__lookup` and
`store__reserve` with their original descriptions and input schemas, plus
the local `pickup`. The server's `clear` tool stays private. Omitting the
allowlist exposes every discovered tool. Review the server's descriptions
and schemas before sending them to a model.

`on_tool_request` sees the prefixed name and can refuse a call before dispatch.
The example allows one lamp per call. The [test](../examples/mcp/mcp_integration_test.cpp)
checks the refusal, the admitted call and the final count on the server.

## Results and timeouts

The binding prefers structured JSON. Otherwise it joins text blocks with
newlines and encodes a JSON string, which the harness sends as plain text.
It skips non-text blocks, returns a fixed notice for those alone and returns
`{}` for no blocks. Tool errors can send the server's error text to the model.
Client failures send a generic error and keep diagnostics in `ToolCall::error`.

Set `mcp::ClientOptions::timeout` for the connection and
`.call_options = {.timeout = std::chrono::seconds{5}}` on the binding to
override it for discovery and tool requests. Progress can restart the timer.
The binding adds no retries. The client can refresh routing and resend once
after a header mismatch.

Discovery blocks the caller. Each tool call blocks `Harness::update()` and
delays other turns on that thread. An update budget cannot interrupt the
call, and cancelling a turn does not stop an in-flight MCP request.
