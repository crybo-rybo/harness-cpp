#pragma once

#include "core/provider.hpp"
#include "kernel/sse.hpp"
#include "kernel/transport/transport.hpp"
#include "machine/turn_machine.hpp"
#include "runtime/queue.hpp"

#include <cstdint>
#include <deque>
#include <harnesscpp/config.hpp>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

class WorkerActor final {
public:
  WorkerActor(Config config, std::shared_ptr<const ProviderAdapter> provider,
              std::shared_ptr<Transport> transport,
              std::shared_ptr<CommandQueue> commands,
              std::shared_ptr<EventQueue> events, std::uint64_t retry_jitter_seed);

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
  // Waits for a tool result or an answer's verdict.
  [[nodiscard]] std::optional<MachineAction>
  wait_for_host(TurnMachine& machine, const SendTurnCommand& turn,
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
  std::shared_ptr<const ProviderAdapter> provider_{};
  std::shared_ptr<Transport> transport_{};
  std::shared_ptr<CommandQueue> commands_{};
  std::shared_ptr<EventQueue> events_{};
  std::uint64_t retry_jitter_seed_{};
  std::deque<SendTurnCommand> pending_{};
};

} // namespace harnesscpp::detail
