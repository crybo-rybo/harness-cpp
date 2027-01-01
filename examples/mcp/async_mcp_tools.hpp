// Reusable opt-in nonblocking MCP tool execution for harness-cpp.
//
// Bridges mcp::Client to harnesscpp::ToolRegistry::add_deferred_dynamic() using
// a bounded worker pool, host-thread coalesced progress delivery, cancellation
// forwarding through ToolReply::stop_token(), and distinct inactivity vs total
// call timeouts.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/harnesscpp.hpp>
#include <mcp/client.hpp>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace harnesscpp::mcp_async {

/// Progress update delivered on the host thread by AsyncMcpExecutor::drain_progress().
struct ProgressEvent {
  /// Turn that issued the tool call.
  harnesscpp::TurnId turn_id{};
  /// Provider-assigned tool call identifier.
  std::string call_id{};
  /// Exposed (prefixed) tool name registered in ToolRegistry.
  std::string tool_name{};
  /// One-based tool round within the turn.
  std::uint32_t round{};
  /// Zero-based index of this call in its round's batch.
  std::uint32_t index{};
  /// Latest progress report received from the MCP server.
  mcp::ProgressReport report{};
};

/// Host-thread callback invoked by AsyncMcpExecutor::drain_progress().
using ProgressCallback = std::move_only_function<void(const ProgressEvent&)>;

/// Execution and backpressure policy for an AsyncMcpExecutor.
struct ExecutorOptions {
  /// Maximum number of MCP tool calls executing simultaneously.
  /// Defaults to 1 (serial). Increase explicitly only for independent tools
  /// that may safely overlap on the connected server.
  std::size_t max_concurrency{1};

  /// Maximum number of accepted tool calls waiting for a worker slot.
  /// When active + pending calls reach max_concurrency + max_pending, new calls
  /// fail immediately without blocking Harness::update().
  std::size_t max_pending{32};

  /// Maximum number of coalesced progress entries retained between
  /// drain_progress() calls. Multiple reports for the same call overwrite in
  /// place. Must be at least 1.
  std::size_t max_pending_progress{64};

  /// Optional callback delivered on the host thread inside drain_progress().
  /// Never invoked on MCP worker or channel threads, and never invoked while
  /// holding executor locks.
  ProgressCallback on_progress{};
};

/// Discovery, naming, concurrency, and timeout policy for one MCP client binding.
struct BindOptions {
  /// Prepended to exposed tool names only. Remote MCP calls always use the
  /// original server tool name.
  std::string prefix{};

  /// Original remote server names to expose. Omit to expose every discovered
  /// tool; pass an empty vector to expose none.
  std::optional<std::vector<std::string>> allowlist{};

  /// Optional original server tool names allowed to execute concurrently when
  /// ExecutorOptions::max_concurrency > 1. When omitted, all tools in this
  /// binding may use the executor's configured max_concurrency (still serial
  /// when max_concurrency == 1). When specified, unlisted tools run serially
  /// with respect to other calls on this executor.
  std::optional<std::vector<std::string>> concurrent_tools{};

  /// Per-call inactivity timeout forwarded to mcp::CallOptions::timeout.
  /// Server progress notifications reset this timer. std::nullopt uses
  /// mcp::ClientOptions::timeout; 0ms disables the inactivity timeout.
  /// Must not be negative.
  std::optional<std::chrono::milliseconds> inactivity_timeout{};

  /// Optional total wall-clock deadline for each individual MCP call once
  /// execution begins. Progress notifications do NOT extend this deadline.
  /// std::nullopt or 0ms disables the total deadline. Must not be negative.
  std::optional<std::chrono::milliseconds> total_timeout{};

  /// Optional MCP log level forwarded to mcp::CallOptions::log_level (modern era).
  std::optional<mcp::LogLevel> log_level{};

  /// Optional stop token for the initial synchronous tools/list discovery call.
  std::stop_token discovery_stop{};
};

/// Bounded off-thread executor for MCP tools registered as deferred handlers.
///
/// Ownership and lifetime:
/// - Keep borrowed MCP server resources (such as an in-process mcp::Server or an
///   mcp::HttpClient) alive until this executor is shut down or destroyed.
/// - Destroy Harness before AsyncMcpExecutor when possible, or call shutdown()
///   explicitly before destroying borrowed server resources. shutdown() cancels
///   queued and in-flight calls, joins all executor threads, and releases all
///   retained mcp::Client references even if Harness still holds registrations.
/// - Call bind_tools(), drain_progress(), and shutdown() from the host thread.
class AsyncMcpExecutor final {
public:
  /// Creates an executor with a fixed pool of `options.max_concurrency` workers.
  [[nodiscard]] static harnesscpp::Result<AsyncMcpExecutor>
  create(ExecutorOptions options = {});

  /// Calls shutdown() on an active executor.
  ~AsyncMcpExecutor();

  AsyncMcpExecutor(AsyncMcpExecutor&& other) noexcept;
  AsyncMcpExecutor& operator=(AsyncMcpExecutor&& other) noexcept;
  AsyncMcpExecutor(const AsyncMcpExecutor&) = delete;
  AsyncMcpExecutor& operator=(const AsyncMcpExecutor&) = delete;

  /// Discovers tools from `client` (reusing mcp::bind_tools validation,
  /// allowlist filtering, and prefixing) and registers them in `registry` via
  /// ToolRegistry::add_deferred_dynamic().
  ///
  /// Registration is all-or-nothing: a duplicate name or invalid schema leaves
  /// `registry` unchanged. Discovery blocks the caller once; subsequent tool
  /// calls run off the host thread without blocking Harness::update().
  [[nodiscard]] harnesscpp::Status bind_tools(harnesscpp::ToolRegistry& registry,
                                              std::shared_ptr<mcp::Client> client,
                                              BindOptions options = {});

  /// Delivers coalesced progress reports on the calling (host) thread.
  ///
  /// Suppresses progress for cancelled, ended, or torn-down calls. Never holds
  /// executor locks while invoking ExecutorOptions::on_progress.
  /// @return Number of progress callbacks invoked.
  std::size_t drain_progress();

  /// Stops accepting new work, cancels queued and in-flight calls, joins all
  /// executor threads, discards pending progress, and releases callbacks and
  /// retained MCP clients. Safe to call more than once.
  void shutdown() noexcept;

  /// Number of calls currently executing on worker threads.
  [[nodiscard]] std::size_t active_count() const noexcept;

  /// Number of accepted calls currently waiting in the pending queue.
  [[nodiscard]] std::size_t pending_count() const noexcept;

private:
  struct State;

  explicit AsyncMcpExecutor(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_{};
};

} // namespace harnesscpp::mcp_async
