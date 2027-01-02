# Synchronous Agent

This documents the synchronous caller-thread `harnesscpp::Agent` (plan steps 1–3
of [synchronous-agent-plan.md](synchronous-agent-plan.md)).

## Overview

- Public header: `<harnesscpp/agent.hpp>`, also re-exported from the umbrella
  header `<harnesscpp/harnesscpp.hpp>`.
- Examples: [examples/agent_quickstart.cpp](../examples/agent_quickstart.cpp)
  (minimal tool call) and
  [examples/agent_streaming.cpp](../examples/agent_streaming.cpp) (inline text
  streaming, follow-up turns, and `reset()`).
- Implementation: [src/agent.cpp](../src/agent.cpp) with direct blocking libcurl
  HTTP in [src/http.cpp](../src/http.cpp).
- Current CMake target: `harness-cpp::agent` (exported by
  `find_package(harness-cpp CONFIG REQUIRED)`; links no worker, turn machine,
  pump, queue, retry scheduler, `curl_multi`, or custom DNS threads). Later
  milestones remove the legacy runtime and promote this to the sole
  `harness-cpp::harness-cpp` target.
- Supported dialects: `ProviderDialect::openai_compatible` and
  `ProviderDialect::anthropic`.

## Build and test

Requires GCC 16.2+ (C++26 reflection), CMake 3.30+, Ninja, and libcurl 7.84+.

```bash
cmake -S . -B build/sync -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++
cmake --build build/sync --target harnesscpp_agent_quickstart_example harnesscpp_agent_streaming_example harnesscpp_agent_tests harnesscpp_agent_tls_probe
ctest --test-dir build/sync -R '^agent\.' --output-on-failure
```

To build and run the full test suite (including preserved legacy tests):

```bash
cmake --build build/sync -j 8
ctest --test-dir build/sync --output-on-failure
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
