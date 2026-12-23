# How a turn works

A **turn** starts with one user message. It can span multiple HTTP requests
while the model gathers information or calls tools. A **conversation** owns
the system prompt and committed messages. One harness serves many
conversations side by side, with at most one pending turn per conversation. Each
can use its own model, sampling and tools.

```mermaid
sequenceDiagram
    participant App as Application thread
    participant IO as Network worker
    participant Model as Model server
    App->>IO: send a message with tool schemas
    IO->>Model: Stream request
    loop While the model requests tools
        Model-->>IO: Tool names and arguments
        IO-->>App: Queue calls for update()
        App->>App: Check policy, validate and run tools
        App->>IO: Tool results or rejections
        IO->>Model: Continue the turn
    end
    Model-->>IO: Text or a typed answer
    IO-->>App: Deliver events through update()
    App->>App: Commit a successful turn and notify the caller
```

## Who does what

- [schema-cpp](https://github.com/crybo-rybo/schema-cpp) reflects your function
  signatures and structs, generates schemas, decodes arguments and encodes
  results. Annotations belong to `schemacpp::`.
- [ToolRegistry](../include/harnesscpp/tool_registry.hpp) controls which functions
  are available. The harness has one, and a conversation can bring its own to use
  instead. A turn takes a snapshot at admission. Registrations added later
  apply to future turns.
- [Harness](../include/harnesscpp/harness.hpp) owns the registry and the network
  worker. It handles provider requests, streaming, retries and tool rounds.
  With `ask<T>()` or `send<T>()`, it also sends the answer's schema as the
  provider's response format. The application thread validates the answer inside
  `update()`. An invalid one goes back to the model for correction, consuming a round.
  An OpenAI-compatible server gets the format in one extra request after the tool
  rounds.
- [Conversation](../include/harnesscpp/conversation.hpp) commits the whole
  exchange before the completion callback. Failure or cancellation leaves the
  previous history intact. Any external changes a tool made still stand. Claude's
  reasoning goes back to it between the requests of a turn and is never committed.

## Threading and lifetime

Use a harness and its handles from one application thread. `send_and_wait()` and
`ask<T>()` pump work while waiting. For a UI or game, call `send()` once and
`update()` regularly. Check the immediate result of `send()` for admission
errors such as `busy`. Check `on_finished` for errors after admission.

A slow tool blocks the thread calling `update()`. A time budget limits how
much work to start in a frame. It cannot interrupt a handler. Keep captured
objects alive through the last callback or until the harness is destroyed.

The network worker is one thread for all turns of a harness. It waits in one
place, for whichever comes first: network data, a command from your thread or the
next retry. So no request waits for another turn's server, retry or tools. Only
callbacks can: a tool handler that runs on your thread delays them for all turns.

- `Config::limits.max_concurrent_requests` caps the requests in flight, 4 by
  default. Further requests wait and go out in the order in which they were ready.
  A turn that waits for a retry or for a tool takes no place.
- The callbacks of one turn arrive in order, and its outcome is the last one.
- Between turns there is no order. A turn sent later can finish first, and the
  text of several turns can arrive interleaved.
- `update()` delivers in the order of arrival. Text of one turn that waits for
  delivery is joined into one callback, so a turn that streams a lot does not
  crowd out the others, even if `max_callbacks` is small.

| Action on a [Turn](../include/harnesscpp/turn.hpp) | Effect |
|---|---|
| Drop the handle | The turn and its callbacks continue. |
| `cancel()` | End the turn at once, whether it waits for its place, the server, a retry or a tool. Continue pumping to observe the outcome. |
| `disconnect()` | Stop callbacks. Tool execution and history updates can continue. |
| Destroy the harness | Cancel outstanding work, discard pending callbacks and join the worker. This does not wait for the server either. |

See the [frame-loop example](../examples/main_loop.cpp) and
[tool controls](guide.md#refuse-or-limit-tool-calls).
