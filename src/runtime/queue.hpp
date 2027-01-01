#pragma once

#include "kernel/transport/curl_transport.hpp"
#include "runtime/worker_messages.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace harnesscpp::detail {

// The bytes an event holds against its turn's queue budget.
[[nodiscard]] std::size_t event_payload_bytes(const WorkerEvent& event) noexcept;

// Reports whether `event` is a deferred value charged against the turn's
// deferred-value ledger rather than the worker's streamed-event ledger.
[[nodiscard]] bool is_deferred_value_event(const WorkerEvent& event) noexcept;

// Per-turn ceilings applied before retaining a deferred outcome in EventQueue.
struct DeferredQueueLimits {
  std::size_t max_value_bytes{};
  std::size_t max_error_bytes{};
};

struct TurnIdHash {
  [[nodiscard]] std::size_t operator()(const TurnId id) const noexcept {
    return std::hash<std::uint64_t>{}(id.value);
  }
};

// The host's side of the worker. The worker waits only for the network, so a push wakes
// it through the transport. The queue shares ownership of the transport so that whoever
// can still push can also still wake it, even while the worker is shutting down. Any
// thread may push. Without a transport, commands only queue up.
class CommandQueue final {
public:
  explicit CommandQueue(std::shared_ptr<CurlTransport> transport = {});

  void push(WorkerCommand command);
  [[nodiscard]] std::optional<WorkerCommand> try_pop();
  [[nodiscard]] std::size_t size() const;

private:
  std::shared_ptr<CurlTransport> transport_{};
  mutable std::mutex mutex_{};
  std::deque<WorkerCommand> values_{};
};

class EventQueue final {
public:
  [[nodiscard]] bool push(WorkerEvent event, std::size_t max_bytes_per_turn);
  // Admits every event of one turn's non-empty batch, or none of them.
  [[nodiscard]] bool push_batch(std::vector<ToolCallEvent> events,
                                std::size_t max_bytes_per_turn);
  // Enqueues a deferred tool resolution from any thread and wakes wait_for_data().
  // Accounts queued values against `limits.max_value_bytes` and queued errors against
  // `limits.max_error_bytes`; an over-budget payload is discarded before queueing and
  // replaced with a zero-byte limit sentinel so the turn settles deterministically.
  // Returns false once close_deferred() has run during Harness teardown.
  [[nodiscard]] bool push_deferred(DeferredToolResultEvent event,
                                   DeferredQueueLimits limits);
  // Rejects all subsequent push_deferred() calls during Harness teardown.
  void close_deferred() noexcept;
  void release(const WorkerEvent& event);
  void release(TurnId turn_id, std::size_t payload_bytes, bool deferred_value = false);

  [[nodiscard]] std::optional<WorkerEvent> try_pop();
  [[nodiscard]] std::size_t size() const;
  // Blocks until an event is queued.
  void wait_for_data();

private:
  using ByteLedger = std::unordered_map<TurnId, std::size_t, TurnIdHash>;

  [[nodiscard]] bool coalesce_delta(const TextDeltaEvent& event,
                                    std::size_t max_bytes_per_turn);
  // Charges one turn's ledger when its queued bytes can still take the payload,
  // under the caller's lock. A refusal leaves the map exactly as it found it, so
  // a rejected push never creates the entry that release()'s erase-at-zero
  // invariant would then have to clear.
  [[nodiscard]] static bool charge_ledger(ByteLedger& ledger, TurnId turn_id,
                                          std::size_t payload_bytes,
                                          std::size_t max_bytes_per_turn);
  static void release_ledger(ByteLedger& ledger, TurnId turn_id,
                             std::size_t payload_bytes) noexcept;

  mutable std::mutex mutex_{};
  std::condition_variable ready_{};
  std::deque<WorkerEvent> values_{};
  ByteLedger bytes_by_turn_{};
  ByteLedger deferred_bytes_by_turn_{};
  bool deferred_closed_{false};
};

} // namespace harnesscpp::detail
