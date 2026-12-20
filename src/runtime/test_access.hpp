#pragma once

#include "core/provider.hpp"
#include "kernel/transport/transport.hpp"
#include "runtime/worker.hpp"

#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/harness.hpp>
#include <harnesscpp/tool_registry.hpp>
#include <memory>

namespace harnesscpp::detail {

class HarnessTestAccess final {
public:
  /// Builds a Harness over injected components. `time` replaces the worker's
  /// steady clock and retry wait; the public Harness::create always passes the
  /// default, which is the real clock. `tools` is adopted exactly as
  /// Harness::create adopts it.
  [[nodiscard]] static Result<Harness>
  create(Config config, std::unique_ptr<ProviderAdapter> provider,
         std::unique_ptr<Transport> transport, std::uint64_t retry_jitter_seed = 0,
         WorkerTimeSource time = {}, ToolRegistry tools = {});
};

} // namespace harnesscpp::detail
