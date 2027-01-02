# Synchronous Agent

This documents the synchronous caller-thread `harnesscpp::Agent` (plan steps 1–4
of [synchronous-agent-plan.md](synchronous-agent-plan.md)).

## Overview

- Public header: `<harnesscpp/harnesscpp.hpp>` (umbrella over `agent.hpp`,
  `config.hpp`, `error.hpp`, `message.hpp`, `tool.hpp`, `version.hpp`, and
  `<schemacpp/schemacpp.hpp>`).
- Examples: [examples/quickstart.cpp](../examples/quickstart.cpp) (minimal tool
  call) and [examples/streaming.cpp](../examples/streaming.cpp) (inline text
  streaming, follow-up turns, and `reset()`).
- Implementation: [src/agent.cpp](../src/agent.cpp), [src/tool.cpp](../src/tool.cpp),
  [src/http.cpp](../src/http.cpp), [src/sse.cpp](../src/sse.cpp), and
  [src/providers/](../src/providers/).
- CMake target: `harness-cpp::harness-cpp` (optional scripted-server testing
  component: `harness-cpp::testing`).
- Supported dialects: `ProviderDialect::openai_compatible` and
  `ProviderDialect::anthropic`.

## Build and test

Requires GCC 16.2+ (C++26 reflection), CMake 3.30+, Ninja, and libcurl 7.84+.

```bash
cmake -S . -B build/lean -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++
cmake --build build/lean -j 8
ctest --test-dir build/lean --output-on-failure
```

## Inline streaming, follow-up, and reset

Pass a second callback argument to `run()` to receive streamed assistant text
deltas on the caller's thread while decoding, before the HTTP transfer finishes:

```cpp
auto reply = agent->run("Where is order 1042?", [](std::string_view delta) {
  std::cout << delta << std::flush;
});
```

- A follow-up `run()` sends prior committed history; `reset()` clears history
  while keeping `system_prompt`, model, and registered tools.
- On error (including refusal, truncation, network/protocol failure, or an
  exception thrown by the text callback), committed history stays unchanged, but
  already-delivered text deltas and executed tool effects cannot be undone and
  the run is never automatically replayed.
- Do not call `run()` concurrently on one `Agent` or mutate the `Agent` or its
  `tools()` from inside a tool handler or text callback.
