# Synchronous Agent (Milestone A)

This documents the synchronous caller-thread `harnesscpp::Agent` added in
Milestone A (plan steps 1–2 of [synchronous-agent-plan.md](synchronous-agent-plan.md)).

## Overview

- Public header: `<harnesscpp/agent.hpp>`, also re-exported from the umbrella
  header `<harnesscpp/harnesscpp.hpp>`.
- Example: [examples/agent_quickstart.cpp](../examples/agent_quickstart.cpp).
- Loop implementation: [src/agent.cpp](../src/agent.cpp) with direct blocking
  libcurl HTTP in [src/http.cpp](../src/http.cpp).
- Current CMake target: `harness-cpp::agent` (exported by `find_package(harness-cpp CONFIG REQUIRED)`; links no worker, turn machine,
  pump, queue, retry scheduler, `curl_multi`, or custom DNS threads). In plan
  step 4, this implementation replaces the legacy runtime as the sole
  `harness-cpp::harness-cpp` target.
- Supported dialect in Milestone A: `ProviderDialect::openai_compatible`.

## Build and test

Requires GCC 16.2+ (C++26 reflection), CMake 3.30+, Ninja, and libcurl 7.84+.

```bash
cmake -S . -B build/sync -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++
cmake --build build/sync --target harnesscpp_agent_quickstart_example harnesscpp_agent_tests harnesscpp_agent_tls_probe
ctest --test-dir build/sync -R '^agent\.' --output-on-failure
```

To build and run the full test suite (including preserved legacy tests):

```bash
cmake --build build/sync
ctest --test-dir build/sync --output-on-failure
```

## Minimal usage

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
