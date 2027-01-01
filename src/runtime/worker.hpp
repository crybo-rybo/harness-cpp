#pragma once

#include "core/provider.hpp"
#include "kernel/sse.hpp"
#include "kernel/transport/curl_transport.hpp"
#include "machine/turn_machine.hpp"
#include "runtime/queue.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <harnesscpp/config.hpp>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

// Runs every accepted turn on one thread. Each turn's TurnMachine decides what happens
// next; the worker gives the machine its input and does what it asks for. The worker
// waits in one place, CurlTransport::poll(), so no turn waits for another one's server,
// back-off or tools. Only commands and events cross threads, each through its queue.
class WorkerActor final {
public:
  WorkerActor(Config config, std::shared_ptr<const ProviderAdapter> provider,
              std::shared_ptr<CurlTransport> transport,
              std::shared_ptr<CommandQueue> commands,
              std::shared_ptr<EventQueue> events, std::uint64_t retry_jitter_seed);

  void run(const std::stop_token& stopped) noexcept;

private:
  // What one request's response has produced so far.
  struct Attempt {
    explicit Attempt(const ResourceLimits& limits)
        : parser(limits.max_sse_event_bytes),
          decode{.max_tool_arguments_bytes = limits.max_tool_arguments_bytes} {}

    SseParser parser;
    ProviderDecodeState decode{};
    std::optional<ModelResponse> completed{};
    // Both sinks live for the whole attempt and are cleared, never reallocated,
    // per chunk and per event, so the streaming path allocates once instead of
    // once per received event.
    std::vector<SseEvent> sse_events{};
    std::vector<ProviderEvent> provider_events{};
  };

  // A turn has a request in flight (attempt), waits for its retry (retry_at), waits for
  // a slot (an entry in waiting_), or waits for the host.
  struct ActiveTurn {
    TurnId id{};
    TurnMachine machine;
    std::optional<Attempt> attempt{};
    std::optional<IssueModelRequest> pending{};
    std::optional<MachineTimePoint> retry_at{};
    MachineTimePoint retry_window_end{MachineTimePoint::max()};
  };

  void accept_command(WorkerCommand command);
  void begin_turn(SendTurnCommand command);
  void wake_due_retries();
  // Gives waiting requests the free slots, first come, first served.
  void start_waiting_requests();
  [[nodiscard]] MachineTimePoint next_retry() const noexcept;

  // Gives a turn its next input and does what its machine then asks for. Input for a
  // turn that is over is dropped. An exception ends this turn only.
  template <typename Input> void step(TurnId turn_id, const Input& input);
  void act(ActiveTurn& turn, std::optional<MachineAction> action);
  void end_turn(TurnId turn_id, WorkerEvent terminal);

  [[nodiscard]] std::optional<MachineAction> start_attempt(ActiveTurn& turn,
                                                           IssueModelRequest issue);
  [[nodiscard]] std::optional<MachineAction>
  finish_attempt(ActiveTurn& turn, Result<TransportResult> transfer);
  [[nodiscard]] std::optional<MachineAction> fail_attempt(ActiveTurn& turn,
                                                          Error error);
  [[nodiscard]] Result<ModelResponse> read_response(ActiveTurn& turn,
                                                    Result<TransportResult> transfer);
  [[nodiscard]] Status consume_chunk(ActiveTurn& turn, std::string_view chunk);
  [[nodiscard]] Status consume_sse_events(ActiveTurn& turn);
  [[nodiscard]] Status consume_provider_events(ActiveTurn& turn);

  void publish_terminal_event(WorkerEvent event);
  [[nodiscard]] std::size_t streamed_event_limit() const noexcept;

  Config config_{};
  std::shared_ptr<const ProviderAdapter> provider_{};
  std::shared_ptr<CurlTransport> transport_{};
  std::shared_ptr<CommandQueue> commands_{};
  std::shared_ptr<EventQueue> events_{};
  std::uint64_t retry_jitter_seed_{};
  // In the order of acceptance. A turn stays at its address until it ends, because its
  // transfer writes to it.
  std::map<TurnId, ActiveTurn> turns_{};
  std::deque<TurnId> waiting_{};
};

} // namespace harnesscpp::detail
