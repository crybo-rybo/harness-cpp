#pragma once

#include "core/provider.hpp"
#include "kernel/sse.hpp"
#include "kernel/transport/transport.hpp"
#include "machine/turn_machine.hpp"
#include "runtime/queue.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <scry/config.hpp>
#include <scry/unique_function.hpp>
#include <stop_token>
#include <string_view>
#include <vector>

namespace scry::detail {

// The worker's only two reads of real time. Both are empty in production,
// meaning the real steady clock and CommandQueue::wait_pop_until; tests fill
// them in so backoff and Retry-After scheduling are assertable to the
// millisecond without waiting on a wall clock. Returning std::nullopt from
// wait_until without stop or cancellation re-checks now() and keeps waiting
// until now() >= deadline, so a fake wait_until must advance the clock.
struct WorkerTimeSource {
  UniqueFunction<MachineTimePoint()> now{};
  UniqueFunction<std::optional<WorkerCommand>(CommandQueue&, const std::stop_token&,
                                              MachineTimePoint)>
      wait_until{};
};

// The rest of what the worker would otherwise read from its surroundings, in
// one struct so the constructor stays within the six-argument limit. In
// production the seed is randomized per Harness; tests pin it to make jitter
// reproducible.
struct WorkerEnvironment {
  std::uint64_t retry_jitter_seed{};
  WorkerTimeSource time{};
};

class WorkerActor final {
public:
  WorkerActor(Config config, std::unique_ptr<ProviderAdapter> provider,
              std::unique_ptr<Transport> transport,
              std::shared_ptr<CommandQueue> commands,
              std::shared_ptr<EventQueue> events, WorkerEnvironment environment = {});

  void run(const std::stop_token& stopped) noexcept;

private:
  struct AttemptState;

  void accept_command(WorkerCommand command);
  void process_turn(SendTurnCommand&& command, const std::stop_token& stopped);
  [[nodiscard]] std::optional<MachineAction>
  failed_attempt(TurnMachine& machine, Error error, TurnId turn_id);
  [[nodiscard]] std::optional<MachineAction>
  perform_attempt(TurnMachine& machine, IssueModelRequest issue,
                  const std::shared_ptr<std::atomic<bool>>& cancelled,
                  const std::stop_token& stopped);
  [[nodiscard]] std::optional<MachineAction>
  wait_for_retry(TurnMachine& machine, const ScheduleRetryWake& wake,
                 const std::shared_ptr<std::atomic<bool>>& cancelled,
                 const std::stop_token& stopped);
  [[nodiscard]] std::optional<MachineAction>
  wait_for_tool(TurnMachine& machine, const SendTurnCommand& turn,
                const std::stop_token& stopped);
  [[nodiscard]] Status consume_sse_events(TurnMachine& machine, AttemptState& state);
  [[nodiscard]] Result<ModelResponse> finish_stream(TurnMachine& machine,
                                                    AttemptState& state);
  [[nodiscard]] Status publish_stream_events(
      TurnMachine& machine, std::vector<ProviderEvent>& provider_events,
      std::optional<ModelResponse>& completed_response, bool semantic_output_consumed);
  [[nodiscard]] Status publish_text_delta(TextDeltaEvent delta, std::uint32_t attempt);
  void publish_terminal_event(WorkerEvent event);
  void publish_unhandled_failure(TurnId turn_id) noexcept;
  [[nodiscard]] std::size_t streamed_event_limit() const noexcept;

  Config config_{};
  std::unique_ptr<ProviderAdapter> provider_{};
  std::unique_ptr<Transport> transport_{};
  std::shared_ptr<CommandQueue> commands_{};
  std::shared_ptr<EventQueue> events_{};
  std::uint64_t retry_jitter_seed_{};
  WorkerTimeSource time_{};
  std::deque<SendTurnCommand> pending_{};
};

} // namespace scry::detail
