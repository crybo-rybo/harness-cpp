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
  // Returns false once close_deferred() has run during Harness teardown.
  [[nodiscard]] bool push_deferred(DeferredToolResultEvent event);
  // Rejects all subsequent push_deferred() calls during Harness teardown.
  void close_deferred() noexcept;
  void release(const WorkerEvent& event);
  void release(TurnId turn_id, std::size_t payload_bytes);

  [[nodiscard]] std::optional<WorkerEvent> try_pop();
  [[nodiscard]] std::size_t size() const;
  // Blocks until an event is queued.
  void wait_for_data();

private:
  [[nodiscard]] bool coalesce_delta(const TextDeltaEvent& event,
                                    std::size_t max_bytes_per_turn);
  // Charges one turn's ledger when its queued bytes can still take the payload,
  // under the caller's lock. A refusal leaves the map exactly as it found it, so
  // a rejected push never creates the entry that release()'s erase-at-zero
  // invariant would then have to clear.
  [[nodiscard]] bool charge(TurnId turn_id, std::size_t payload_bytes,
                            std::size_t max_bytes_per_turn);

  mutable std::mutex mutex_{};
  std::condition_variable ready_{};
  std::deque<WorkerEvent> values_{};
  std::unordered_map<TurnId, std::size_t, TurnIdHash> bytes_by_turn_{};
  bool deferred_closed_{false};
};

} // namespace harnesscpp::detail
