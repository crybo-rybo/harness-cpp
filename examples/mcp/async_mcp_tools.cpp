#include "async_mcp_tools.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mcp/bind_tools.hpp>
#include <mcp/content.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp::mcp_async {
namespace {

[[nodiscard]] harnesscpp::Error invalid_argument(std::string message) {
  return harnesscpp::Error{
      .category = harnesscpp::ErrorCategory::invalid_argument,
      .message = std::move(message),
  };
}

[[nodiscard]] harnesscpp::Error invalid_state(std::string message) {
  return harnesscpp::Error{
      .category = harnesscpp::ErrorCategory::invalid_state,
      .message = std::move(message),
  };
}

// Host-only tool diagnostic: leaves model_message empty so harness-cpp sends
// its fixed generic tool error to the model and keeps internals in ToolCall::error.
[[nodiscard]] harnesscpp::Error host_only_tool_error(std::string host_message) {
  return harnesscpp::tool_error(schemacpp::Error{
      .message = std::move(host_message),
      .model_message = {},
      .stage = schemacpp::ErrorStage::handler,
  });
}

[[nodiscard]] harnesscpp::Error map_mcp_discovery_error(const mcp::ClientError& error) {
  harnesscpp::ErrorCategory category = harnesscpp::ErrorCategory::protocol;
  switch (error.fault) {
  case mcp::Fault::transport:
    category = harnesscpp::ErrorCategory::network;
    break;
  case mcp::Fault::cancelled:
    category = harnesscpp::ErrorCategory::cancelled;
    break;
  case mcp::Fault::protocol:
    category = harnesscpp::ErrorCategory::invalid_argument;
    break;
  case mcp::Fault::timeout:
    category = harnesscpp::ErrorCategory::network;
    break;
  case mcp::Fault::unauthorized:
    category = harnesscpp::ErrorCategory::authentication;
    break;
  case mcp::Fault::rejected:
  case mcp::Fault::tool:
  case mcp::Fault::mismatch:
  case mcp::Fault::unanswered:
    category = harnesscpp::ErrorCategory::protocol;
    break;
  }
  return harnesscpp::Error{
      .category = category,
      .message = error.message,
  };
}

// Preserves mcp::bind_tools() result and error semantics for successful calls
// and server-reported tool errors.
void resolve_mcp_tool_result(mcp::ToolResult result,
                             harnesscpp::ToolReply<schemacpp::Json>& reply) {
  if (result.is_error) {
    std::string text = result.text();
    if (text.empty()) {
      text = "the tool failed";
    }
    auto error = harnesscpp::tool_error(text, text);
    error.tool_stage = schemacpp::ErrorStage::handler;
    static_cast<void>(reply.fail(std::move(error)));
    return;
  }
  if (result.structured_content) {
    static_cast<void>(reply.complete(std::move(*result.structured_content)));
    return;
  }
  if (result.content.empty()) {
    static_cast<void>(reply.complete(schemacpp::Json{.text = "{}"}));
    return;
  }

  // Match mcp::bind_tools: preserve empty text blocks, including leading newlines.
  std::optional<std::string> text;
  for (auto& block : result.content) {
    if (auto* part = std::get_if<mcp::TextContent>(&block)) {
      if (text) {
        *text += '\n';
        *text += part->text;
      } else {
        text = std::move(part->text);
      }
    }
  }
  if (!text) {
    static_cast<void>(
        reply.complete(schemacpp::Json{.text = R"("[non-text content omitted]")"}));
    return;
  }
  static_cast<void>(
      reply.complete(schemacpp::Json{.text = schemacpp::escape_json_string(*text)}));
}

[[nodiscard]] std::chrono::steady_clock::time_point
steady_deadline(const std::chrono::milliseconds span) noexcept {
  const auto now = std::chrono::steady_clock::now();
  const auto max_tp = std::chrono::steady_clock::time_point::max();
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(max_tp - now);
  if (span >= remaining) {
    return max_tp;
  }
  return now + span;
}

struct CallPolicy {
  std::optional<std::chrono::milliseconds> inactivity_timeout{};
  std::optional<std::chrono::milliseconds> total_timeout{};
  std::optional<mcp::LogLevel> log_level{};
};

struct QueuedCancelHook {
  std::optional<std::stop_callback<std::function<void()>>> callback{};
};

enum class CallState : std::uint8_t {
  running,
  completed,
  timed_out,
  shut_down,
};

struct ActiveCall {
  explicit ActiveCall(const std::chrono::steady_clock::time_point deadline =
                          std::chrono::steady_clock::time_point::max()) noexcept
      : total_deadline(deadline) {}

  std::stop_source call_stop{};
  const std::chrono::steady_clock::time_point total_deadline;
  std::atomic<CallState> state{CallState::running};

  [[nodiscard]] bool is_expired(const std::chrono::steady_clock::time_point now =
                                    std::chrono::steady_clock::now()) const noexcept {
    return total_deadline != std::chrono::steady_clock::time_point::max() &&
           now >= total_deadline;
  }

  [[nodiscard]] bool is_inactive() const noexcept {
    return state.load(std::memory_order_acquire) != CallState::running || is_expired();
  }

  // Transitions running -> target at most once and returns the winning state.
  CallState finish_as(const CallState target) noexcept {
    CallState expected = CallState::running;
    if (state.compare_exchange_strong(expected, target, std::memory_order_acq_rel,
                                      std::memory_order_acquire)) {
      return target;
    }
    return expected;
  }
};

struct DeadlineEntry {
  std::chrono::steady_clock::time_point deadline{};
  std::uint64_t job_id{};
  std::shared_ptr<ActiveCall> active{};
};

struct PendingProgress {
  std::uint64_t job_id{};
  std::stop_token stop_token{};
  std::shared_ptr<ActiveCall> active{};
  ProgressEvent event{};
};

struct QueuedJob {
  std::uint64_t id{};
  std::size_t client_index{};
  std::string remote_name{};
  std::string exposed_name{};
  harnesscpp::TurnId turn_id{};
  std::string call_id{};
  std::uint32_t round{};
  std::uint32_t index{};
  schemacpp::Json arguments{};
  harnesscpp::ToolReply<schemacpp::Json> reply{};
  std::stop_token reply_stop{};
  CallPolicy policy{};
  bool concurrent{false};
};

} // namespace

struct AsyncMcpExecutor::State final
    : std::enable_shared_from_this<AsyncMcpExecutor::State> {
  State(const std::size_t max_concurrency, const std::size_t max_pending,
        const std::size_t max_pending_progress, ProgressCallback on_progress)
      : max_concurrency_(max_concurrency), capacity_(max_concurrency + max_pending),
        max_pending_progress_(max_pending_progress),
        has_progress_callback_(static_cast<bool>(on_progress)) {
    if (on_progress) {
      progress_callback_ = std::make_shared<ProgressCallback>(std::move(on_progress));
    }
  }

  ~State() { shutdown(); }

  harnesscpp::Status start_workers() {
    workers_.reserve(max_concurrency_);
    try {
      for (std::size_t i = 0; i < max_concurrency_; ++i) {
        workers_.emplace_back([this] { run_worker(); });
      }
    } catch (const std::system_error& error) {
      shutdown();
      return std::unexpected(invalid_state(
          std::string{"failed to start MCP executor worker: "} + error.what()));
    }
    return {};
  }

  std::optional<std::size_t> register_client(std::shared_ptr<mcp::Client> client) {
    const std::scoped_lock lock{mutex_};
    if (stopping_) {
      return std::nullopt;
    }
    const std::size_t index = clients_.size();
    clients_.push_back(std::move(client));
    return index;
  }

  void submit(const std::size_t client_index, std::string remote_name,
              std::string exposed_name, const harnesscpp::ToolCallContext& context,
              schemacpp::Json arguments, harnesscpp::ToolReply<schemacpp::Json> reply,
              const CallPolicy& policy, const bool concurrent) {
    if (reply.cancelled()) {
      return;
    }

    const std::uint64_t job_id =
        next_job_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto job = std::make_shared<QueuedJob>();
    job->id = job_id;
    job->client_index = client_index;
    job->remote_name = std::move(remote_name);
    job->exposed_name = std::move(exposed_name);
    job->turn_id = context.turn_id;
    job->call_id = std::string{context.call_id};
    job->round = context.round;
    job->index = context.index;
    job->arguments = std::move(arguments);
    job->reply_stop = reply.stop_token();
    job->reply = std::move(reply);
    job->policy = policy;
    job->concurrent = concurrent;

    // Register queued cancellation outside mutex_ so a stop already requested
    // runs synchronously without re-entering mutex_. The hook is owned solely
    // by queued_hooks_/retired_hooks_, never by the callback itself.
    auto hook = std::make_shared<QueuedCancelHook>();
    std::weak_ptr<State> weak_state = shared_from_this();
    hook->callback.emplace(job->reply_stop,
                           [weak_state = std::move(weak_state), job_id] {
                             if (auto self = weak_state.lock()) {
                               self->cancel_queued(job_id);
                             }
                           });

    std::vector<std::shared_ptr<QueuedCancelHook>> retired;
    std::optional<std::string> immediate_error;
    bool accepted = false;
    {
      const std::scoped_lock lock{mutex_};
      retired.swap(retired_hooks_);
      if (stopping_ || client_index >= clients_.size() || !clients_[client_index]) {
        immediate_error = "MCP executor is shut down";
      } else if (job->reply.cancelled()) {
        // Turn was cancelled before enqueueing; do not run or report an error.
      } else if (active_count_ + queued_.size() >= capacity_) {
        immediate_error = "MCP executor pending queue is full";
      } else {
        queued_hooks_.emplace(job_id, std::move(hook));
        queued_.push_back(job);
        accepted = true;
      }
    }

    // Destroy rejected hook and retired hooks outside mutex_.
    hook.reset();
    retired.clear();

    if (accepted) {
      cv_.notify_one();
      return;
    }
    if (immediate_error) {
      static_cast<void>(job->reply.fail(host_only_tool_error(*immediate_error)));
    }
  }

  std::size_t drain_progress() {
    if (draining_.exchange(true, std::memory_order_acq_rel)) {
      return 0;
    }
    struct DrainGuard {
      std::atomic<bool>& flag;
      ~DrainGuard() { flag.store(false, std::memory_order_release); }
    } guard{draining_};

    std::deque<PendingProgress> batch;
    std::shared_ptr<ProgressCallback> callback;
    {
      const std::scoped_lock lock{progress_mutex_};
      if (progress_stopping_ || !progress_callback_ || progress_queue_.empty()) {
        return 0;
      }
      batch.swap(progress_queue_);
      callback = progress_callback_;
    }

    std::size_t delivered = 0;
    for (const auto& entry : batch) {
      if (entry.stop_token.stop_requested() || entry.active->is_inactive() ||
          is_progress_stopping()) {
        continue;
      }
      (*callback)(entry.event);
      ++delivered;
    }
    return delivered;
  }

  void shutdown() noexcept {
    std::call_once(shutdown_once_, [this] { shutdown_impl(); });
  }

  [[nodiscard]] std::size_t active_count() const noexcept {
    const std::scoped_lock lock{mutex_};
    return active_count_;
  }

  [[nodiscard]] std::size_t pending_count() const noexcept {
    const std::scoped_lock lock{mutex_};
    return queued_.size();
  }

  [[nodiscard]] bool is_stopping() const noexcept {
    return stopping_atomic_.load(std::memory_order_acquire);
  }

private:
  [[nodiscard]] bool can_start_front() const noexcept {
    if (queued_.empty()) {
      return false;
    }
    const auto& front = queued_.front();
    if (front->concurrent) {
      return !serial_active_;
    }
    return active_count_ == 0;
  }

  void cancel_queued(const std::uint64_t job_id) noexcept {
    std::shared_ptr<QueuedJob> dropped_job;
    {
      const std::scoped_lock lock{mutex_};
      const auto found = std::ranges::find_if(
          queued_, [job_id](const auto& entry) { return entry->id == job_id; });
      if (found == queued_.end()) {
        return;
      }
      dropped_job = std::move(*found);
      queued_.erase(found);
      if (const auto hook_it = queued_hooks_.find(job_id);
          hook_it != queued_hooks_.end()) {
        // Defer destroying the stop_callback until outside this callback.
        retired_hooks_.push_back(std::move(hook_it->second));
        queued_hooks_.erase(hook_it);
      }
    }
    // Destroy dropped_job (whose reply is already cancelled) outside mutex_.
    dropped_job.reset();
    cv_.notify_all();
  }

  void run_worker() {
    for (;;) {
      std::shared_ptr<QueuedJob> job;
      std::shared_ptr<mcp::Client> client;
      std::shared_ptr<QueuedCancelHook> queued_hook;
      std::shared_ptr<ActiveCall> active;
      std::vector<std::shared_ptr<QueuedCancelHook>> retired;
      {
        std::unique_lock lock{mutex_};
        cv_.wait(lock, [this] { return stopping_ || can_start_front(); });
        retired.swap(retired_hooks_);
        if (stopping_) {
          lock.unlock();
          retired.clear();
          return;
        }
        job = std::move(queued_.front());
        queued_.pop_front();
        if (const auto hook_it = queued_hooks_.find(job->id);
            hook_it != queued_hooks_.end()) {
          queued_hook = std::move(hook_it->second);
          queued_hooks_.erase(hook_it);
        }
        if (job->client_index < clients_.size()) {
          client = clients_[job->client_index];
        }
        const auto deadline =
            (job->policy.total_timeout &&
             *job->policy.total_timeout > std::chrono::milliseconds{0})
                ? steady_deadline(*job->policy.total_timeout)
                : std::chrono::steady_clock::time_point::max();
        active = std::make_shared<ActiveCall>(deadline);
        active_calls_.emplace(job->id, active);
        ++active_count_;
        if (!job->concurrent) {
          serial_active_ = true;
        }
      }

      // Destroy queued stop_callback and retired hooks outside mutex_.
      queued_hook.reset();
      retired.clear();

      execute_job(*job, std::move(client), std::move(active));

      {
        const std::scoped_lock lock{mutex_};
        active_calls_.erase(job->id);
        --active_count_;
        if (!job->concurrent) {
          serial_active_ = false;
        }
      }
      cv_.notify_all();
    }
  }

  void execute_job(QueuedJob& job, std::shared_ptr<mcp::Client> client,
                   std::shared_ptr<ActiveCall> active) {
    struct FinishGuard {
      ActiveCall* call;
      ~FinishGuard() { static_cast<void>(call->finish_as(CallState::completed)); }
    } finish_guard{active.get()};

    if (job.reply.cancelled()) {
      return;
    }
    if (is_stopping() || !client) {
      static_cast<void>(active->finish_as(CallState::shut_down));
      static_cast<void>(job.reply.fail(
          host_only_tool_error("MCP executor shut down before tool call started")));
      return;
    }

    // Forward host turn cancellation / Harness teardown directly to mcp::Client.
    const std::stop_callback forward_cancel(
        job.reply_stop, [active] { active->call_stop.request_stop(); });

    bool deadline_armed = false;
    if (active->total_deadline != std::chrono::steady_clock::time_point::max()) {
      if (!arm_deadline(job.id, active)) {
        if (!job.reply.cancelled()) {
          static_cast<void>(job.reply.fail(host_only_tool_error(
              is_stopping() ? "MCP executor shut down before tool call started"
                            : "MCP executor could not arm total deadline timer")));
        }
        return;
      }
      deadline_armed = true;
    }

    struct DeadlineDisarm {
      State* state;
      std::uint64_t id;
      bool armed;
      ~DeadlineDisarm() {
        if (armed) {
          state->disarm_deadline(id);
        }
      }
    } disarm{this, job.id, deadline_armed};

    mcp::CallOptions mcp_call{};
    mcp_call.stop = active->call_stop.get_token();
    mcp_call.timeout = job.policy.inactivity_timeout;
    mcp_call.log_level = job.policy.log_level;
    // Always supply a progress callback so mcp::Client sends a progressToken
    // and resets the inactivity timeout when the server reports progress.
    mcp_call.progress =
        [this, job_id = job.id, turn_id = job.turn_id, call_id = job.call_id,
         tool_name = job.exposed_name, round = job.round, index = job.index,
         reply_stop = job.reply_stop, active](const mcp::ProgressReport& report) {
          record_progress(job_id, turn_id, call_id, tool_name, round, index, reply_stop,
                          active, report);
        };

    auto result = client->call_tool(job.remote_name, job.arguments, mcp_call);

    // Atomically lock in one terminal state (enforcing total deadline even if the
    // timer thread lagged or the transport returned success after stop/shutdown)
    // and purge queued progress before resolving job.reply.
    const CallState desired =
        active->is_expired() ? CallState::timed_out : CallState::completed;
    const CallState terminal = active->finish_as(desired);
    purge_progress(job.id);

    if (deadline_armed) {
      disarm_deadline(job.id);
      disarm.armed = false;
    }

    if (job.reply.cancelled()) {
      return;
    }

    if (terminal == CallState::timed_out) {
      static_cast<void>(job.reply.fail(host_only_tool_error(
          "MCP tool '" + job.remote_name + "' exceeded total deadline")));
      return;
    }

    if (terminal == CallState::shut_down) {
      static_cast<void>(job.reply.fail(host_only_tool_error(
          "MCP executor shut down while tool '" + job.remote_name + "' was running")));
      return;
    }

    if (!result) {
      const auto& error = result.error();
      if (error.fault == mcp::Fault::timeout) {
        static_cast<void>(job.reply.fail(
            host_only_tool_error("MCP tool '" + job.remote_name +
                                 "' inactivity timeout: " + error.message)));
        return;
      }
      if (error.fault == mcp::Fault::cancelled && job.reply.cancelled()) {
        return;
      }
      static_cast<void>(job.reply.fail(host_only_tool_error(error.message)));
      return;
    }

    resolve_mcp_tool_result(std::move(*result), job.reply);
  }

  bool arm_deadline(const std::uint64_t job_id, std::shared_ptr<ActiveCall> active) {
    const auto deadline = active->total_deadline;
    const std::scoped_lock lock{timer_mutex_};
    if (timer_stopping_) {
      return false;
    }
    if (!timer_thread_.joinable()) {
      try {
        timer_thread_ = std::jthread{[this] { run_timer(); }};
      } catch (const std::system_error&) {
        return false;
      }
    }
    deadlines_.push_back(DeadlineEntry{
        .deadline = deadline,
        .job_id = job_id,
        .active = std::move(active),
    });
    timer_cv_.notify_one();
    return true;
  }

  void disarm_deadline(const std::uint64_t job_id) noexcept {
    bool removed = false;
    {
      const std::scoped_lock lock{timer_mutex_};
      removed = std::erase_if(deadlines_, [job_id](const DeadlineEntry& entry) {
                  return entry.job_id == job_id;
                }) > 0;
    }
    if (removed) {
      timer_cv_.notify_one();
    }
  }

  void run_timer() {
    std::unique_lock lock{timer_mutex_};
    for (;;) {
      if (timer_stopping_) {
        return;
      }
      if (deadlines_.empty()) {
        timer_cv_.wait(lock, [this] { return timer_stopping_ || !deadlines_.empty(); });
        continue;
      }
      const auto earliest =
          std::ranges::min_element(deadlines_, {}, &DeadlineEntry::deadline);
      // Copy deadline by value before unlocking in wait_until; concurrent
      // arm/disarm calls may reallocate or erase elements of deadlines_.
      const auto next_deadline = earliest->deadline;
      const auto now = std::chrono::steady_clock::now();
      if (next_deadline > now) {
        timer_cv_.wait_until(lock, next_deadline);
        continue;
      }
      std::vector<std::pair<std::uint64_t, std::shared_ptr<ActiveCall>>> expired;
      for (auto it = deadlines_.begin(); it != deadlines_.end();) {
        if (it->deadline <= now) {
          expired.emplace_back(it->job_id, std::move(it->active));
          it = deadlines_.erase(it);
        } else {
          ++it;
        }
      }
      lock.unlock();
      for (const auto& [job_id, call] : expired) {
        if (call->finish_as(CallState::timed_out) == CallState::timed_out) {
          purge_progress(job_id);
          call->call_stop.request_stop();
        }
      }
      lock.lock();
    }
  }

  void record_progress(const std::uint64_t job_id, const harnesscpp::TurnId turn_id,
                       const std::string& call_id, const std::string& tool_name,
                       const std::uint32_t round, const std::uint32_t index,
                       const std::stop_token& reply_stop,
                       const std::shared_ptr<ActiveCall>& active,
                       const mcp::ProgressReport& report) {
    if (reply_stop.stop_requested() || active->is_inactive() ||
        !has_progress_callback_.load(std::memory_order_acquire)) {
      return;
    }
    const std::scoped_lock lock{progress_mutex_};
    if (progress_stopping_ || !progress_callback_ || reply_stop.stop_requested() ||
        active->is_inactive()) {
      return;
    }
    for (auto& existing : progress_queue_) {
      if (existing.job_id == job_id) {
        existing.event.report = report;
        return;
      }
    }
    if (progress_queue_.size() >= max_pending_progress_) {
      std::erase_if(progress_queue_, [](const PendingProgress& entry) {
        return entry.stop_token.stop_requested() || entry.active->is_inactive();
      });
    }
    if (progress_queue_.size() >= max_pending_progress_) {
      progress_queue_.pop_front();
    }
    progress_queue_.push_back(PendingProgress{
        .job_id = job_id,
        .stop_token = reply_stop,
        .active = active,
        .event =
            ProgressEvent{
                .turn_id = turn_id,
                .call_id = call_id,
                .tool_name = tool_name,
                .round = round,
                .index = index,
                .report = report,
            },
    });
  }

  void purge_progress(const std::uint64_t job_id) noexcept {
    if (!has_progress_callback_.load(std::memory_order_acquire)) {
      return;
    }
    const std::scoped_lock lock{progress_mutex_};
    std::erase_if(progress_queue_, [job_id](const PendingProgress& entry) {
      return entry.job_id == job_id;
    });
  }

  [[nodiscard]] bool is_progress_stopping() const noexcept {
    const std::scoped_lock lock{progress_mutex_};
    return progress_stopping_;
  }

  void shutdown_impl() noexcept {
    std::deque<std::shared_ptr<QueuedJob>> pending_jobs;
    std::unordered_map<std::uint64_t, std::shared_ptr<QueuedCancelHook>> pending_hooks;
    std::vector<std::shared_ptr<QueuedCancelHook>> retired;
    std::vector<std::shared_ptr<ActiveCall>> active_snapshot;
    std::vector<std::jthread> workers;
    {
      const std::scoped_lock lock{mutex_};
      stopping_ = true;
      stopping_atomic_.store(true, std::memory_order_release);
      pending_jobs.swap(queued_);
      pending_hooks.swap(queued_hooks_);
      retired.swap(retired_hooks_);
      active_snapshot.reserve(active_calls_.size());
      for (const auto& [id, active] : active_calls_) {
        active_snapshot.push_back(active);
      }
      workers.swap(workers_);
    }

    // Mark still-running calls as shut down (preserving any call that already
    // finished before shutdown began) and request cooperative cancellation on
    // their MCP transports before joining workers.
    for (const auto& active : active_snapshot) {
      if (active->finish_as(CallState::shut_down) == CallState::shut_down) {
        active->call_stop.request_stop();
      }
    }

    // Stop and join the total-deadline watcher thread.
    std::jthread timer_thread;
    {
      const std::scoped_lock lock{timer_mutex_};
      timer_stopping_ = true;
      deadlines_.clear();
      timer_thread = std::move(timer_thread_);
    }
    timer_cv_.notify_all();
    if (timer_thread.joinable()) {
      timer_thread.join();
    }

    // Discard pending progress and release user progress callback outside locks.
    std::shared_ptr<ProgressCallback> dropped_callback;
    {
      const std::scoped_lock lock{progress_mutex_};
      progress_stopping_ = true;
      has_progress_callback_.store(false, std::memory_order_release);
      progress_queue_.clear();
      dropped_callback = std::move(progress_callback_);
    }
    dropped_callback.reset();

    cv_.notify_all();

    // Destroy queued cancel hooks and fail queued calls outside all locks.
    pending_hooks.clear();
    retired.clear();
    for (const auto& job : pending_jobs) {
      if (!job->reply.cancelled()) {
        static_cast<void>(job->reply.fail(
            host_only_tool_error("MCP executor shut down before tool call started")));
      }
    }
    pending_jobs.clear();

    // Join every worker thread before releasing retained MCP clients.
    for (auto& worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }

    std::vector<std::shared_ptr<mcp::Client>> dropped_clients;
    std::vector<std::shared_ptr<QueuedCancelHook>> final_retired;
    {
      const std::scoped_lock lock{mutex_};
      dropped_clients.swap(clients_);
      final_retired.swap(retired_hooks_);
    }
    final_retired.clear();
    dropped_clients.clear();
  }

  std::size_t max_concurrency_{1};
  std::size_t capacity_{1};
  std::size_t max_pending_progress_{64};

  mutable std::mutex mutex_{};
  std::condition_variable cv_{};
  bool stopping_{false};
  std::atomic<bool> stopping_atomic_{false};
  std::atomic<std::uint64_t> next_job_id_{0};
  std::size_t active_count_{0};
  bool serial_active_{false};
  std::deque<std::shared_ptr<QueuedJob>> queued_{};
  std::unordered_map<std::uint64_t, std::shared_ptr<QueuedCancelHook>> queued_hooks_{};
  std::vector<std::shared_ptr<QueuedCancelHook>> retired_hooks_{};
  std::unordered_map<std::uint64_t, std::shared_ptr<ActiveCall>> active_calls_{};
  std::vector<std::shared_ptr<mcp::Client>> clients_{};
  std::vector<std::jthread> workers_{};

  std::mutex timer_mutex_{};
  std::condition_variable timer_cv_{};
  bool timer_stopping_{false};
  std::vector<DeadlineEntry> deadlines_{};
  std::jthread timer_thread_{};

  mutable std::mutex progress_mutex_{};
  bool progress_stopping_{false};
  std::atomic<bool> has_progress_callback_{false};
  std::atomic<bool> draining_{false};
  std::deque<PendingProgress> progress_queue_{};
  std::shared_ptr<ProgressCallback> progress_callback_{};

  std::once_flag shutdown_once_{};
};

AsyncMcpExecutor::AsyncMcpExecutor(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

AsyncMcpExecutor::~AsyncMcpExecutor() { shutdown(); }

AsyncMcpExecutor::AsyncMcpExecutor(AsyncMcpExecutor&& other) noexcept = default;

AsyncMcpExecutor& AsyncMcpExecutor::operator=(AsyncMcpExecutor&& other) noexcept {
  if (this != &other) {
    shutdown();
    state_ = std::move(other.state_);
  }
  return *this;
}

harnesscpp::Result<AsyncMcpExecutor> AsyncMcpExecutor::create(ExecutorOptions options) {
  if (options.max_concurrency == 0) {
    return std::unexpected(invalid_argument("max_concurrency must be at least 1"));
  }
  if (options.max_pending_progress == 0) {
    return std::unexpected(invalid_argument("max_pending_progress must be at least 1"));
  }
  if (options.max_pending >
      std::numeric_limits<std::size_t>::max() - options.max_concurrency) {
    return std::unexpected(
        invalid_argument("max_concurrency + max_pending exceeds size_t limit"));
  }
  auto state = std::make_shared<State>(options.max_concurrency, options.max_pending,
                                       options.max_pending_progress,
                                       std::move(options.on_progress));
  if (auto started = state->start_workers(); !started) {
    return std::unexpected(std::move(started).error());
  }
  return AsyncMcpExecutor{std::move(state)};
}

harnesscpp::Status AsyncMcpExecutor::bind_tools(harnesscpp::ToolRegistry& registry,
                                                std::shared_ptr<mcp::Client> client,
                                                BindOptions options) {
  auto state = state_;
  if (!state || state->is_stopping()) {
    return std::unexpected(invalid_state("AsyncMcpExecutor is not active"));
  }
  if (!client) {
    return std::unexpected(invalid_argument("client must not be null"));
  }
  if (options.inactivity_timeout &&
      *options.inactivity_timeout < std::chrono::milliseconds{0}) {
    return std::unexpected(invalid_argument("inactivity_timeout must not be negative"));
  }
  if (options.total_timeout && *options.total_timeout < std::chrono::milliseconds{0}) {
    return std::unexpected(invalid_argument("total_timeout must not be negative"));
  }

  // Verify the target registry is active even when zero tools will be bound.
  if (auto manifest = registry.to_json(); !manifest) {
    return std::unexpected(std::move(manifest).error());
  }

  std::unordered_set<std::string> concurrent_set;
  if (options.concurrent_tools) {
    for (const auto& name : *options.concurrent_tools) {
      if (name.empty() || !concurrent_set.insert(name).second) {
        return std::unexpected(
            invalid_argument("empty or duplicate name in concurrent_tools: " + name));
      }
    }
  }

  // Reuse mcp::bind_tools() for discovery, server-name validation, allowlist
  // filtering, and prefixing instead of duplicating protocol discovery logic.
  mcp::BindToolsOptions discovery{
      .prefix = options.prefix,
      .allowlist = std::move(options.allowlist),
      .call_options =
          mcp::CallOptions{
              .progress = {},
              .stop = options.discovery_stop,
              .timeout = options.inactivity_timeout,
              .log_level = options.log_level,
          },
  };
  auto bound = mcp::bind_tools(client, std::move(discovery));
  if (!bound) {
    return std::unexpected(map_mcp_discovery_error(bound.error()));
  }

  struct PreparedTool {
    harnesscpp::ToolDefinition definition{};
    std::string remote_name{};
    bool concurrent{false};
  };

  std::vector<PreparedTool> prepared;
  prepared.reserve(bound->size());
  std::unordered_set<std::string> matched_concurrent;
  harnesscpp::ToolRegistry probe;
  for (auto& tool : *bound) {
    const std::string exposed_name = std::move(tool.name);
    const std::string remote_name = exposed_name.substr(options.prefix.size());
    if (registry.contains(exposed_name)) {
      return std::unexpected(invalid_argument("a tool named \"" + exposed_name +
                                              "\" is already registered"));
    }

    bool allow_concurrent = true;
    if (options.concurrent_tools) {
      allow_concurrent = concurrent_set.contains(remote_name);
      if (allow_concurrent) {
        matched_concurrent.insert(remote_name);
      }
    }
    harnesscpp::ToolDefinition definition{
        .name = exposed_name,
        .description = std::move(tool.description),
        .input_schema = std::move(tool.input_schema),
        .strict = false,
    };
    if (auto checked = probe.add_deferred_dynamic(
            definition, [](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json>) {});
        !checked) {
      return checked;
    }
    prepared.push_back(PreparedTool{
        .definition = std::move(definition),
        .remote_name = remote_name,
        .concurrent = allow_concurrent,
    });
  }
  if (options.concurrent_tools && matched_concurrent.size() != concurrent_set.size()) {
    for (const auto& name : concurrent_set) {
      if (!matched_concurrent.contains(name)) {
        return std::unexpected(
            invalid_argument("unknown tool in concurrent_tools: " + name));
      }
    }
  }

  // Drop synchronous bound handlers immediately so only State retains client.
  bound->clear();

  if (prepared.empty()) {
    return {};
  }

  const auto client_index = state->register_client(std::move(client));
  if (!client_index) {
    return std::unexpected(invalid_state("AsyncMcpExecutor is not active"));
  }

  const CallPolicy policy{
      .inactivity_timeout = options.inactivity_timeout,
      .total_timeout = options.total_timeout,
      .log_level = options.log_level,
  };

  for (auto& item : prepared) {
    const std::string exposed_name = item.definition.name;
    auto status = registry.add_deferred_dynamic(
        std::move(item.definition),
        [state, index = *client_index, remote_name = std::move(item.remote_name),
         exposed_name, policy, concurrent = item.concurrent](
            const harnesscpp::ToolCallContext& context, schemacpp::Json arguments,
            harnesscpp::ToolReply<schemacpp::Json> reply) {
          state->submit(index, remote_name, exposed_name, context, std::move(arguments),
                        std::move(reply), policy, concurrent);
        });
    if (!status) {
      return status;
    }
  }
  return {};
}

std::size_t AsyncMcpExecutor::drain_progress() {
  // Retain an owning snapshot for the entire call so callback-initiated
  // shutdown or replacement of *this cannot destroy State while draining.
  auto state = state_;
  return state ? state->drain_progress() : 0;
}

void AsyncMcpExecutor::shutdown() noexcept {
  auto state = state_;
  if (state) {
    state->shutdown();
  }
}

std::size_t AsyncMcpExecutor::active_count() const noexcept {
  auto state = state_;
  return state ? state->active_count() : 0;
}

std::size_t AsyncMcpExecutor::pending_count() const noexcept {
  auto state = state_;
  return state ? state->pending_count() : 0;
}

} // namespace harnesscpp::mcp_async
