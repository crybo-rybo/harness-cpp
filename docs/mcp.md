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

Discovery blocks the caller. With `mcp::bind_tools`, each tool call blocks
`Harness::update()` and delays other turns on that thread; an update budget
cannot interrupt the call, and cancelling a turn does not stop an in-flight
MCP request.

## Nonblocking MCP execution

For frame-based apps or multi-conversation hosts, the standalone example
project includes a reusable opt-in executor in
[async_mcp_tools.hpp](../examples/mcp/async_mcp_tools.hpp) and a runnable
example in [mcp_async_tools.cpp](../examples/mcp/mcp_async_tools.cpp). It
registers discovered MCP tools through `ToolRegistry::add_deferred_dynamic()`
and forwards `ToolReply::stop_token()` to each `mcp::Client::call_tool()` call
so ordinary C++ tools stay synchronous while slow MCP calls run off the host
thread.

```cpp
auto executor = harnesscpp::mcp_async::AsyncMcpExecutor::create({
    .max_concurrency = 1, // serial by default; raise only for independent tools
    .max_pending = 32,
    .on_progress = [](const harnesscpp::mcp_async::ProgressEvent& event) {
      // Runs on the host thread inside executor->drain_progress().
    },
});
auto bound = executor->bind_tools(
    tools, client,
    {
        .prefix = "store__",
        .allowlist = std::vector<std::string>{"lookup", "reserve"},
        .inactivity_timeout = std::chrono::seconds{5},
        .total_timeout = std::chrono::seconds{30},
    });
```

Pump `executor->drain_progress()` alongside `harness->update()` on the host
thread. `ctest --test-dir build/mcp-example --output-on-failure` runs all
offline MCP tests (both the synchronous and nonblocking suites), or run the
nonblocking binaries directly from the same build directory:

```sh
./build/mcp-example/mcp_async_tools
./build/mcp-example/mcp_async_tools --stdio
./build/mcp-example/mcp_async_tests
```

- **Concurrency and queue bounds:** `max_concurrency` defaults to `1` (serial)
  and allocates a fixed worker pool (never a thread per call, no detached
  jobs). Opt into parallel execution for independent tools by setting
  `max_concurrency > 1`, optionally narrowing parallelism to specific original
  server tool names via `BindOptions::concurrent_tools`. Calls beyond
  `max_concurrency + max_pending` fail immediately without blocking
  `Harness::update()`. `harness-cpp` matches deferred results by call ID and
  preserves provider ordering even when parallel MCP calls finish out of order.
- **Cancellation, progress, and timeouts:** `Turn::cancel()`, `Harness::cancel()`,
  and `~Harness()` immediately evict queued work (so cancelled queued calls
  never start) and cancel in-flight MCP calls. Progress notifications are
  coalesced per call in a bounded queue and delivered only on the host thread
  from `drain_progress()` outside all locks; late progress and results are
  suppressed after completion, deadline expiry, cancellation, or teardown.
  `inactivity_timeout` forwards to `mcp::CallOptions::timeout` (reset whenever
  the server sends progress), while `total_timeout` enforces an overall
  wall-clock deadline per call that progress cannot extend. Cancellation and
  total deadlines signal the underlying MCP transport cooperatively via
  `mcp::CallOptions::stop`; even if a slow transport flushes a late progress
  report or late successful response after expiry, the executor suppresses the
  late progress and settles the call with a single host-only total-deadline
  error (never delivering a late success and never retrying).
- **Ownership and shutdown:** Keep borrowed server resources (an in-process
  `mcp::Server` or `mcp::HttpClient`) alive until `AsyncMcpExecutor::shutdown()`
  or `~AsyncMcpExecutor()` completes. Prefer destroying `Harness` before
  `AsyncMcpExecutor`, or call `executor->shutdown()` explicitly before tearing
  down borrowed resources; `shutdown()` marks still-running calls as shut down
  (resolving them with a host-only shutdown error if `Harness` is still alive,
  even if a delayed transport later flushes success, while preserving calls
  that already completed), cancels queued and in-flight calls, joins all
  executor threads, discards undelivered progress, and releases retained
  `mcp::Client` references even if `Harness` still lives.
