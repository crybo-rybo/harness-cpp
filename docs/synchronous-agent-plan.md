# A synchronous C++26 agent

> Historical planning record written before the `harness.cpp` rename. The synchronous redesign described below is complete. See [README.md](../README.md) and [docs/reference.md](reference.md) for current usage.

**Agreed direction.** Make a breaking change from
[v0.15.0](https://github.com/crybo-rybo/harness.cpp/releases/tag/v0.15.0)
(`08c4c4e87d28138417386fbce099fd2f49955e37`). Ship one synchronous agent
loop. Drop the asynchronous runtime and its public API. The exact signatures
below are proposals.

**Make an ordinary C++ function available to a model and run the conversation
until the model answers.** The caller owns the thread. The library owns the
tool loop. A reader should be able to open `src/agent.cpp` and see the whole
sequence in one function.

## The example to design around

```cpp
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>

[[= schemacpp::tool{"Track an order"}]]
std::string order_status(int order_id) {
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

## First acceptance test

Compile the quickstart as written. For the offline test, point the same agent
at the scripted server and record calls to the reflected function.

1. The first request advertises `order_status` with a required integer
   `order_id`. The application supplies no JSON schema.
2. The server requests order 1042 in a fragmented stream. The function runs
   exactly once on the thread that called `run()` and receives the integer 1042.
3. The second request carries `Out for delivery` with the original call ID.
   The server answers `Order 1042 is on its way.` and `run()` returns that
   sentence. There is no third request.

Also test a direct answer. It takes one request and invokes no tools.

## Proposed API choices

- **One agent owns one conversation.** A follow-up `run()` uses the previous
  exchange. `reset()` clears history and keeps the instructions, model and tools.
  Use another agent for an independent conversation. No separate conversation
  setup, per-conversation overrides or shared history snapshots.
- **One call runs to completion.** HTTP, streaming callbacks and tool functions
  run on the caller's thread. Tools execute in model order. The caller must
  serialize access and leave the agent and its registrations alone during a run.
  No work continues after return. An application that needs a background thread
  can run the whole call there, including its tools.
- **One result path.** Keep `Result<T>`, `describe()` and a small reply with
  text and usage. A streaming callback receives text as it arrives. Completion
  and errors come from the return value. No handles, polling or finish callback.
- **One registration example.** Start with `add<^^function>()` and schema-cpp.
  Add a stateful form only when a concrete example needs it. Keep provider
  tool-call IDs for matching results. Remove runtime turn IDs.

## What the loop does

1. Stage the user's message locally alongside a read-only view of prior history.
2. Ask the model for one complete response. Let the provider handle wire formats
   and partial stream events.
3. If the response is final, commit the staged exchange and return the answer.
4. Otherwise check the tool budget, validate calls, invoke registered functions
   and append their results with the original call IDs. Go back to step 2.

Keep finite round, call and byte limits. An unknown tool or invalid argument
must never invoke a handler. Return a bounded diagnostic to the model when it
can correct the call. Fail on an incomplete stream, invalid protocol or
exhausted budget. Failure leaves committed history unchanged. It cannot undo
streamed text or external tool effects, so never automatically replay a run.

## What comes forward from v0.15.0

| Area | Decision |
| --- | --- |
| Provider requests, SSE parsing, JSON helpers and reflection | Reuse the tested code. Keep Anthropic and OpenAI-compatible wire details in provider files. |
| HTTP | Use one blocking libcurl easy transfer per request. Keep TLS checks, timeouts, bounded responses and credential redaction. Let libcurl resolve names. Verify timeout behavior on supported resolver builds before promising deadlines. |
| Tools and history | Keep binding, argument checks and result encoding. Store ordinary owned values. Remove frozen registries, pending routes and cross-thread message ownership. |
| Runtime | Delete the worker, pump, queues, turn handles, scheduling, custom DNS threads, multi-transfer polling and action-based turn machine. No asynchronous wrapper or compatibility runtime. |
| Advanced features | Leave automatic retries, cancellation, typed-answer correction, persistence, dynamic tools and MCP out of the first version. Revisit typed answers first as a separate example after the core works. |
| Testing | Keep scripted HTTP replies for offline verification. Test helpers may use threads. The agent library must work without the testing component. |

## Implementation order

**1. Establish a safe starting point.** Start a development branch at the exact
release tag. Leave existing branches and tags intact. The four subsequent merges
added MCP integration, its dependency update, deferred replies and the MCP
executor. Keep those changes out of this branch. Run the release tests and
record any existing failures. Use the release as a reference throughout.

**2. Prove one complete tool call.** Write the acceptance test first, then
build the example above against a new
direct loop and a blocking HTTP function. Start with the OpenAI-compatible
provider used in the example. Reuse the scripted server and the fragmented
tool-call case in `tests/integration/openai_integration_tests.cpp`. Build this
path without linking the old runtime. Avoid an adapter over `send_and_wait()`,
which drives `update()` internally.

**3. Cover the behavior worth keeping.** Exercise the same loop with Anthropic.
Add follow-up and reset examples, then inline text streaming. Port the relevant
cases from `tests/integration/tool_loop_tests.cpp` and the provider fixtures.
Check ordered multiple calls, invalid arguments, limits, fragmented streams,
refusals, TLS failures and redacted errors. Force a failure after a tool runs
and verify unchanged history and no duplicate execution. Contain callback
exceptions at the libcurl boundary.

**4. Remove the old path and simplify the tree.** Make the new implementation
the sole library target. Delete the runtime and tests that exercise only its
scheduling guarantees. Retain the behavioral tests ported above. Put
`agent.cpp`, `tool.cpp`, `http.cpp` and `sse.cpp` directly under `src/`,
with provider code under `src/providers/`. Keep private helpers beside their
callers. Preserve lint coverage for reflection-free code when updating CMake.

**5. Ship the smaller contract.** Keep the package name, namespace and umbrella
include. Replace the old quickstart, main-loop guidance and API contract tests.
Document the breaking changes, especially caller-thread execution and ownership
of history. Point users who rely on `send()` and `update()` to the existing
release. Verify the README example, offline suite, compile-time tool diagnostics
and a clean installed-package consumer with testing support disabled.

## Where to stop

Stop when the examples above work, both providers share one readable loop,
and a contributor can trace a tool call without learning a scheduler. Any
further feature should start with a C++ example that shows why it belongs in
the library. There is no planned second runtime.
