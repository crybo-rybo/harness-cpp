// Deterministic offline tests for nonblocking MCP tool execution.
// Uses real mcp::Server / mcp::Client and harnesscpp::testing::ScriptedServer.
// All test assertions execute exclusively on the host (main) thread.
#include "async_mcp_tools.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <mcp/channel.hpp>
#include <mcp/content.hpp>
#include <mcp/server.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <schemacpp/schemacpp.hpp>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
namespace mcp_async = harnesscpp::mcp_async;
namespace testing = harnesscpp::testing;

namespace {

constexpr auto kTestTimeout = 10s;

struct TestFailure : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void require(const bool condition, const std::string_view message) {
  if (!condition) {
    throw TestFailure{std::string{message}};
  }
}

struct Gate {
  void open() {
    {
      const std::scoped_lock lock{mutex};
      opened = true;
    }
    cv.notify_all();
  }

  // Returns true if opened, false if stopped or timed out.
  bool wait(const std::stop_token& stop,
            const std::chrono::milliseconds timeout = kTestTimeout) {
    std::unique_lock lock{mutex};
    return cv.wait_for(lock, stop, timeout, [this] { return opened; });
  }

  bool wait_plain(const std::chrono::milliseconds timeout = kTestTimeout) {
    std::unique_lock lock{mutex};
    return cv.wait_for(lock, timeout, [this] { return opened; });
  }

  std::mutex mutex{};
  std::condition_variable_any cv{};
  bool opened{false};
};

struct SignalCounter {
  void increment() {
    {
      const std::scoped_lock lock{mutex};
      ++value;
    }
    cv.notify_all();
  }

  bool wait_at_least(const int target,
                     const std::chrono::milliseconds timeout = kTestTimeout) {
    std::unique_lock lock{mutex};
    return cv.wait_for(lock, timeout, [this, target] { return value >= target; });
  }

  int load() const {
    const std::scoped_lock lock{mutex};
    return value;
  }

  mutable std::mutex mutex{};
  std::condition_variable cv{};
  int value{0};
};

struct PeakTracker {
  void enter() {
    const int current = active.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = peak.load(std::memory_order_relaxed);
    while (current > prev && !peak.compare_exchange_weak(prev, current)) {
    }
  }

  void leave() { active.fetch_sub(1, std::memory_order_acq_rel); }

  std::atomic<int> active{0};
  std::atomic<int> peak{0};
};

struct ResultBlock {
  std::string type;
  std::string tool_use_id;
  std::string content;
  bool is_error;

  bool operator==(const ResultBlock&) const = default;
};

std::vector<ResultBlock> extract_tool_results(const testing::CapturedRequest& request) {
  const auto json = schemacpp::JsonView::parse(request.body);
  require(json.has_value(), "request body must be valid JSON");
  const auto messages = json->find("messages");
  require(messages.has_value() && !messages->empty(), "messages must be non-empty");
  const auto content =
      messages->at(messages->size() - 1).and_then([](const auto& last) {
        return last.find("content");
      });
  require(content.has_value(), "last message must have content");
  const auto decoded = schemacpp::decode<std::vector<ResultBlock>>(*content);
  require(decoded.has_value(), "tool_result blocks must decode");
  return *decoded;
}

template <typename Predicate>
bool pump_until(harnesscpp::Harness& harness, mcp_async::AsyncMcpExecutor* executor,
                Predicate&& predicate,
                const std::chrono::milliseconds timeout = kTestTimeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    if (executor != nullptr) {
      executor->drain_progress();
    }
    static_cast<void>(harness.update());
    std::this_thread::yield();
  }
  return predicate();
}

void enqueue_match(testing::ScriptedServer& server, std::string match,
                   std::string stream) {
  testing::ScriptedResponse response;
  response.match = std::move(match);
  response.body_chunks.push_back(std::move(stream));
  server.enqueue(std::move(response));
}

struct EchoPayload {
  std::string tag;
  int value;
};

// 1. Slow MCP call must not block Harness::update(), local sync tools, or another
// conversation.
void test_slow_call_and_other_conversation_progress() {
  struct SlowServer {
    Gate entered;
    Gate release;
    std::atomic<int> calls{0};

    [[= mcp::tool{"Slow remote operation"}]] mcp::Result<EchoPayload>
        slow_op(std::string tag, std::stop_token stop) {
      calls.fetch_add(1, std::memory_order_relaxed);
      entered.open();
      if (!release.wait(stop)) {
        return mcp::fail("stopped");
      }
      return EchoPayload{.tag = std::move(tag), .value = 42};
    }
  };

  auto impl = std::make_shared<SlowServer>();
  mcp::Server server{"slow", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto executor = mcp_async::AsyncMcpExecutor::create({.max_concurrency = 1});
  require(executor.has_value(), "executor create failed");

  const auto host_thread = std::this_thread::get_id();
  std::atomic<bool> local_ran_on_host{false};
  std::atomic<int> local_calls{0};

  harnesscpp::ToolRegistry tools;
  require(tools
              .add_dynamic({.name = "local_ping",
                            .description = "Synchronous local tool",
                            .input_schema = {.text = R"({"type":"object"})"}},
                           [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                             local_calls.fetch_add(1, std::memory_order_relaxed);
                             local_ran_on_host.store(std::this_thread::get_id() ==
                                                         host_thread,
                                                     std::memory_order_relaxed);
                             return schemacpp::Json{.text = R"({"ok":true})"};
                           })
              .has_value(),
          "local tool registration failed");
  require(executor->bind_tools(tools, client, {.prefix = "svc__"}).has_value(),
          "async bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(
      *provider, "start slow",
      testing::anthropic_tool_stream({
          {.id = "slow-1", .name = "svc__slow_op", .arguments = R"({"tag":"alpha"})"},
      }));
  enqueue_match(*provider, R"("tool_use_id":"slow-1")",
                testing::anthropic_text_stream("Slow finished."));
  enqueue_match(*provider, "fast other",
                testing::anthropic_tool_stream({
                    {.id = "loc-1", .name = "local_ping", .arguments = "{}"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"loc-1")",
                testing::anthropic_text_stream("Fast finished."));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  auto slow_conv = harnesscpp::Conversation::create({});
  auto fast_conv = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> slow_done;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> fast_done;

  auto slow_turn = harness->send(
      slow_conv, "start slow",
      {.on_finished = [&](auto res) { slow_done.emplace(std::move(res)); }});
  require(slow_turn.has_value(), "slow send failed");

  require(
      pump_until(*harness, &*executor, [&] { return impl->entered.wait_plain(0ms); }),
      "slow MCP tool did not start");
  require(!slow_done.has_value(), "slow turn must still be in flight");

  // Unrelated conversation runs a synchronous local tool and finishes while slow MCP
  // call is still blocked.
  auto fast_turn = harness->send(
      fast_conv, "fast other",
      {.on_finished = [&](auto res) { fast_done.emplace(std::move(res)); }});
  require(fast_turn.has_value(), "fast send failed");
  require(pump_until(*harness, &*executor, [&] { return fast_done.has_value(); }),
          "fast conversation stalled behind slow MCP call");
  require(*fast_done && (**fast_done).text == "Fast finished.",
          "fast conversation completion mismatch");
  require(local_calls.load() == 1 && local_ran_on_host.load(),
          "ordinary tool did not run synchronously on host thread");
  require(!slow_done.has_value(), "slow turn should still be blocked on gate");

  impl->release.open();
  require(pump_until(*harness, &*executor, [&] { return slow_done.has_value(); }),
          "slow conversation did not complete after gate release");
  require(*slow_done && (**slow_done).text == "Slow finished.",
          "slow conversation completion mismatch");
  require(impl->calls.load() == 1, "slow tool should run once");
}

// 2. Registry admission (on_tool_request), turn tool call limit, bounded pending queue
// backpressure without blocking update(), and validation / atomic bind.
void test_admission_limits_and_queue_bounds() {
  struct QueueServer {
    Gate first_entered;
    Gate release_first;
    std::atomic<int> calls{0};
    PeakTracker peak;

    [[= mcp::tool{"Gated work"}]] std::string work(int id, std::stop_token stop) {
      peak.enter();
      const int n = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (id == 1) {
        first_entered.open();
        static_cast<void>(release_first.wait(stop));
      }
      peak.leave();
      return "done-" + std::to_string(id) + "-seq-" + std::to_string(n);
    }

    [[= mcp::tool{"Private tool"}]] void secret() {}
  };

  // Option validation checks.
  require(!mcp_async::AsyncMcpExecutor::create({.max_concurrency = 0}).has_value(),
          "max_concurrency=0 must fail");
  require(!mcp_async::AsyncMcpExecutor::create({.max_pending_progress = 0}).has_value(),
          "max_pending_progress=0 must fail");

  auto impl = std::make_shared<QueueServer>();
  mcp::Server server{"queue", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  // Serial (max_concurrency = 1), max_pending = 1 -> capacity = 2.
  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 1,
      .max_pending = 1,
  });
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  require(!executor
               ->bind_tools(tools, client,
                            {.inactivity_timeout = std::chrono::milliseconds{-1}})
               .has_value(),
          "negative inactivity_timeout must fail");
  require(
      !executor
           ->bind_tools(tools, client, {.total_timeout = std::chrono::milliseconds{-1}})
           .has_value(),
      "negative total_timeout must fail");
  require(!executor
               ->bind_tools(tools, client,
                            {.allowlist = std::vector<std::string>{"work"},
                             .concurrent_tools = std::vector<std::string>{"missing"}})
               .has_value(),
          "unknown concurrent_tools entry must fail");

  // Pre-register a conflicting name to verify all-or-nothing bind.
  require(
      tools
          .add_dynamic({.name = "q__secret",
                        .description = "Existing",
                        .input_schema = {.text = R"({"type":"object"})"}},
                       [](schemacpp::Json) { return schemacpp::Json{.text = "{}"}; })
          .has_value(),
      "pre-register failed");
  require(!executor->bind_tools(tools, client, {.prefix = "q__"}).has_value(),
          "duplicate tool name must fail bind");
  require(!tools.contains("q__work"),
          "failed bind_tools must leave ToolRegistry unchanged");

  // Bind allowlisted "work" only.
  require(
      executor
          ->bind_tools(tools, client,
                       {.prefix = "q__", .allowlist = std::vector<std::string>{"work"}})
          .has_value(),
      "allowlisted bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");

  // Turn 1: 4 calls in one round; max_tool_calls_per_turn = 4, one refused by
  // on_tool_request (id=99), leaving 3 admitted calls for capacity 2 -> id=3 fails
  // immediately due to bounded queue without blocking update().
  enqueue_match(*provider, "queue test",
                testing::anthropic_tool_stream({
                    {.id = "refused", .name = "q__work", .arguments = R"({"id":99})"},
                    {.id = "c1", .name = "q__work", .arguments = R"({"id":1})"},
                    {.id = "c2", .name = "q__work", .arguments = R"({"id":2})"},
                    {.id = "c3", .name = "q__work", .arguments = R"({"id":3})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"c1")",
                testing::anthropic_text_stream("Queue handled."));

  // Turn 2: max_tool_calls_per_turn = 1 rejects 2nd call before deferred handler runs.
  enqueue_match(*provider, "limit test",
                testing::anthropic_tool_stream({
                    {.id = "l1", .name = "q__work", .arguments = R"({"id":10})"},
                    {.id = "l2", .name = "q__work", .arguments = R"({"id":11})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"l1")",
                testing::anthropic_text_stream("Limit handled."));

  harnesscpp::Config cfg{
      .base_url = provider->url(),
      .api_key = "offline",
      .model = "test",
      .max_tool_calls_per_turn = 4,
  };
  auto harness = harnesscpp::Harness::create(cfg, std::move(tools));
  require(harness.has_value(), "Harness create failed");

  auto conv1 = harnesscpp::Conversation::create({});
  std::vector<harnesscpp::ToolCall> observed;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> done1;

  auto turn1 = harness->send(
      conv1, "queue test",
      {
          .on_tool_request = [](const harnesscpp::ToolRequest& req)
              -> std::optional<harnesscpp::ToolRejection> {
            if (req.context.call_id == "refused") {
              return harnesscpp::ToolRejection{"denied by host policy"};
            }
            return std::nullopt;
          },
          .on_tool_call =
              [&](const harnesscpp::ToolCall& call) { observed.push_back(call); },
          .on_finished = [&](auto res) { done1.emplace(std::move(res)); },
      });
  require(turn1.has_value(), "turn1 send failed");

  // Wait until c1 enters the server AND c3 has already been rejected immediately on
  // update() while c1 is still blocked!
  require(pump_until(*harness, &*executor,
                     [&] {
                       bool saw_c3 = false;
                       for (const auto& c : observed) {
                         if (c.id == "c3") {
                           saw_c3 = true;
                         }
                       }
                       return impl->first_entered.wait_plain(0ms) && saw_c3;
                     }),
          "c3 should fail immediately on queue pressure while c1 is blocked");
  require(!done1.has_value(), "turn1 must still wait for c1 and c2");
  require(executor->pending_count() == 1, "c2 should occupy the single pending slot");

  impl->release_first.open();
  require(pump_until(*harness, &*executor, [&] { return done1.has_value(); }),
          "turn1 did not finish");
  require(*done1 && (**done1).text == "Queue handled.", "turn1 completion mismatch");
  require((**done1).rejected_tool_call_count == 1, "expected 1 admission refusal");
  require(impl->calls.load() == 2, "only c1 and c2 should have executed on server");
  require(impl->peak.peak.load() == 1,
          "default serial executor must never overlap calls");

  bool checked_c3 = false;
  for (const auto& c : observed) {
    if (c.id == "c3") {
      checked_c3 = true;
      require(c.is_error, "c3 must be marked as error");
      require(c.result.text == R"({"error":"tool handler returned an error"})",
              "c3 must send generic error to model");
      require(c.error.has_value() &&
                  c.error->message.find("pending queue is full") != std::string::npos,
              "c3 host diagnostic must report queue pressure");
    }
  }
  require(checked_c3, "c3 observation missing");

  // Now verify max_tool_calls_per_turn prevents excess MCP calls from running.
  harnesscpp::ToolRegistry tools2;
  require(
      executor
          ->bind_tools(tools2, client,
                       {.prefix = "q__", .allowlist = std::vector<std::string>{"work"}})
          .has_value(),
      "second bind failed");
  cfg.max_tool_calls_per_turn = 1;
  auto harness2 = harnesscpp::Harness::create(cfg, std::move(tools2));
  require(harness2.has_value(), "Harness2 create failed");
  const int calls_before = impl->calls.load();
  auto conv2 = harnesscpp::Conversation::create({});
  auto comp2 = harness2->send_and_wait(conv2, "limit test");
  require(comp2.has_value(), "turn2 failed");
  require(comp2->rejected_tool_call_count == 1, "turn2 should reject 2nd call");
  require(impl->calls.load() == calls_before + 1,
          "tool call beyond max_tool_calls_per_turn must not reach MCP server");
}

// 3. Cancel in-flight call AND cancel queued pending call so cancelled queued work
// never starts.
void test_cancel_in_flight_and_queued_work() {
  struct CancelServer {
    Gate c1_entered;
    Gate c1_cancelled_on_server;
    Gate hold_c1;
    std::atomic<int> c2_runs{0};
    std::atomic<int> c3_runs{0};

    [[= mcp::tool{"Cancellable job"}]] std::string job(std::string name,
                                                       std::stop_token stop) {
      if (name == "c1") {
        c1_entered.open();
        if (!hold_c1.wait(stop)) {
          if (stop.stop_requested()) {
            c1_cancelled_on_server.open();
          }
          return "cancelled";
        }
        return "c1-ok";
      }
      if (name == "c2") {
        c2_runs.fetch_add(1, std::memory_order_relaxed);
        return "c2-ok";
      }
      if (name == "c3") {
        c3_runs.fetch_add(1, std::memory_order_relaxed);
        return "c3-ok";
      }
      return "other";
    }
  };

  auto impl = std::make_shared<CancelServer>();
  mcp::Server server{"cancel", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 1,
      .max_pending = 4,
  });
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  require(executor->bind_tools(tools, client, {.prefix = "s__"}).has_value(),
          "bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(*provider, "turn one",
                testing::anthropic_tool_stream({
                    {.id = "t1-c1", .name = "s__job", .arguments = R"({"name":"c1"})"},
                    {.id = "t1-c2", .name = "s__job", .arguments = R"({"name":"c2"})"},
                }));
  enqueue_match(*provider, "turn two",
                testing::anthropic_tool_stream({
                    {.id = "t2-c3", .name = "s__job", .arguments = R"({"name":"c3"})"},
                }));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  auto conv1 = harnesscpp::Conversation::create({});
  auto conv2 = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> done1;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> done2;

  // Send turn1 first and wait until c1 is established on the lone worker with c2
  // queued behind it before submitting turn2 (provider response order across
  // concurrent turns is otherwise unconstrained).
  auto turn1 =
      harness->send(conv1, "turn one",
                    {.on_finished = [&](auto res) { done1.emplace(std::move(res)); }});
  require(turn1.has_value(), "turn1 send failed");
  require(pump_until(*harness, &*executor,
                     [&] {
                       return impl->c1_entered.wait_plain(0ms) &&
                              executor->active_count() == 1 &&
                              executor->pending_count() == 1;
                     }),
          "expected c1 in flight and c2 queued before sending turn2");

  auto turn2 =
      harness->send(conv2, "turn two",
                    {.on_finished = [&](auto res) { done2.emplace(std::move(res)); }});
  require(turn2.has_value(), "turn2 send failed");
  require(
      pump_until(*harness, &*executor, [&] { return executor->pending_count() == 2; }),
      "expected c3 queued behind c2 while c1 remains active");

  // Cancel queued turn2 FIRST while c1 is still running: c3 must immediately leave
  // pending queue and never execute.
  require(turn2->cancel(), "turn2 cancel failed");
  require(executor->pending_count() == 1,
          "cancelled queued call must release pending slot immediately");
  require(pump_until(*harness, &*executor, [&] { return done2.has_value(); }),
          "turn2 did not finish cancelled");
  require(!*done2 && done2->error().category == harnesscpp::ErrorCategory::cancelled,
          "turn2 must report cancelled");

  // Now cancel turn1 (in-flight c1 + queued c2).
  require(turn1->cancel(), "turn1 cancel failed");
  require(executor->pending_count() == 0, "c2 must be evicted from pending queue");
  require(impl->c1_cancelled_on_server.wait_plain(),
          "in-flight MCP server call did not receive cancellation");
  require(pump_until(*harness, &*executor, [&] { return done1.has_value(); }),
          "turn1 did not finish cancelled");
  require(!*done1 && done1->error().category == harnesscpp::ErrorCategory::cancelled,
          "turn1 must report cancelled");
  require(
      pump_until(*harness, &*executor, [&] { return executor->active_count() == 0; }),
      "executor worker did not become idle after cancel");
  require(impl->c2_runs.load() == 0 && impl->c3_runs.load() == 0,
          "cancelled queued work must never execute");
}

// 4. Distinguish inactivity timeout reset by progress from a total deadline, and never
// retry ambiguous side effects.
void test_inactivity_vs_total_deadline_and_no_retry() {
  struct TimeoutServer {
    std::atomic<int> progress_ok_calls{0};
    std::atomic<int> stall_calls{0};
    std::atomic<int> endless_calls{0};
    Gate stall_cancelled;
    Gate endless_cancelled;

    [[= mcp::tool{"Reports progress periodically then finishes"}]] std::string
        progress_ok(mcp::Progress progress, std::stop_token stop) {
      progress_ok_calls.fetch_add(1, std::memory_order_relaxed);
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock{m};
      for (int step = 1; step <= 5; ++step) {
        progress.report(static_cast<double>(step), 5.0, "step");
        if (cv.wait_for(lock, stop, 35ms, [] { return false; })) {
          break;
        }
        if (stop.stop_requested()) {
          return "stopped";
        }
      }
      return "completed-with-progress";
    }

    [[= mcp::tool{"Stalls silently without progress"}]] std::string
        stall(std::stop_token stop) {
      stall_calls.fetch_add(1, std::memory_order_relaxed);
      Gate never;
      static_cast<void>(never.wait(stop, 5s));
      if (stop.stop_requested()) {
        stall_cancelled.open();
      }
      return "never";
    }

    [[= mcp::tool{"Reports progress forever until stopped"}]] std::string
        endless_progress(mcp::Progress progress, std::stop_token stop) {
      endless_calls.fetch_add(1, std::memory_order_relaxed);
      std::mutex m;
      std::condition_variable_any cv;
      std::unique_lock lock{m};
      double step = 0.0;
      while (!stop.stop_requested()) {
        step += 1.0;
        progress.report(step, std::nullopt, "still-working");
        static_cast<void>(cv.wait_for(lock, stop, 25ms, [] { return false; }));
      }
      endless_cancelled.open();
      return "stopped";
    }
  };

  auto impl = std::make_shared<TimeoutServer>();
  mcp::Server server{"timeouts", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto executor = mcp_async::AsyncMcpExecutor::create({.max_concurrency = 1});
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  // Sub-binding A: inactivity = 120ms, total = 2000ms (progress_ok runs ~175ms > 120ms
  // and must succeed; stall must fail with inactivity timeout).
  require(
      executor
          ->bind_tools(tools, client,
                       {.prefix = "a__",
                        .allowlist = std::vector<std::string>{"progress_ok", "stall"},
                        .inactivity_timeout = 120ms,
                        .total_timeout = 2000ms})
          .has_value(),
      "bind A failed");
  // Sub-binding B: inactivity = 120ms, total = 200ms (endless_progress resets
  // inactivity every 25ms but must still hit total deadline!).
  require(executor
              ->bind_tools(tools, client,
                           {.prefix = "b__",
                            .allowlist = std::vector<std::string>{"endless_progress"},
                            .inactivity_timeout = 120ms,
                            .total_timeout = 200ms})
              .has_value(),
          "bind B failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(*provider, "check progress ok",
                testing::anthropic_tool_stream({
                    {.id = "p-ok", .name = "a__progress_ok", .arguments = "{}"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"p-ok")",
                testing::anthropic_text_stream("ok"));

  enqueue_match(*provider, "check stall",
                testing::anthropic_tool_stream({
                    {.id = "p-stall", .name = "a__stall", .arguments = "{}"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"p-stall")",
                testing::anthropic_text_stream("stalled"));

  enqueue_match(*provider, "check total",
                testing::anthropic_tool_stream({
                    {.id = "p-total", .name = "b__endless_progress", .arguments = "{}"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"p-total")",
                testing::anthropic_text_stream("deadline"));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  // (a) Progress resets inactivity timeout -> succeeds.
  {
    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "check progress ok",
                      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { seen = c; },
                       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "send progress_ok failed");
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "progress_ok timed out");
    require(*done && seen.has_value() && !seen->is_error,
            "progress_ok should succeed when progress resets inactivity timeout");
    require(seen->result.text == R"("completed-with-progress")",
            "unexpected progress_ok result");
    require(impl->progress_ok_calls.load() == 1, "progress_ok must run once");
  }

  // (b) Silent stall triggers inactivity timeout, no retry, host-only diagnostic.
  {
    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "check stall",
                      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { seen = c; },
                       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "send stall failed");
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "stall turn did not finish");
    require(*done && seen.has_value() && seen->is_error,
            "stall must produce a tool error");
    require(seen->result.text == R"({"error":"tool handler returned an error"})",
            "stall must send generic error to model");
    require(seen->error.has_value() &&
                seen->error->message.find("inactivity timeout") != std::string::npos,
            "stall host diagnostic must identify inactivity timeout");
    require(impl->stall_cancelled.wait_plain(),
            "inactivity timeout must notify server cancellation");
    require(impl->stall_calls.load() == 1,
            "ambiguous timed-out call must never be retried");
  }

  // (c) Endless progress keeps resetting inactivity, but total deadline still stops it.
  {
    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "check total",
                      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { seen = c; },
                       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "send endless_progress failed");
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "endless_progress turn did not finish");
    require(*done && seen.has_value() && seen->is_error,
            "endless_progress must fail at total deadline");
    require(seen->result.text == R"({"error":"tool handler returned an error"})",
            "total deadline must send generic error to model");
    require(seen->error.has_value() &&
                seen->error->message.find("total deadline") != std::string::npos,
            "host diagnostic must identify total deadline");
    require(impl->endless_cancelled.wait_plain(),
            "total deadline must cancel server call");
    require(impl->endless_calls.load() == 1,
            "total-deadline failure must never be retried");
  }
}

// 5. Progress delivered strictly on host thread, coalesced per call, callback invoked
// outside locks (safe to cancel/drain reentrantly), and suppressed on cancel/teardown.
void test_progress_host_thread_coalescing_and_suppression() {
  struct ProgressServer {
    Gate batch_sent;
    Gate release;
    Gate cancel_progress_sent;
    Gate cancel_release;
    Gate teardown_progress_sent;
    Gate teardown_release;

    [[= mcp::tool{"Emits a burst of progress reports"}]] std::string
        burst(std::string mode, mcp::Progress progress, std::stop_token stop) {
      if (mode == "coalesce") {
        for (int i = 1; i <= 10; ++i) {
          progress.report(static_cast<double>(i), 10.0, "step-" + std::to_string(i));
        }
        batch_sent.open();
        static_cast<void>(release.wait(stop));
        return "coalesced-ok";
      }
      if (mode == "cancel") {
        progress.report(1.0, 2.0, "before-cancel");
        cancel_progress_sent.open();
        static_cast<void>(cancel_release.wait(stop));
        return "cancelled";
      }
      progress.report(1.0, 2.0, "before-teardown");
      teardown_progress_sent.open();
      static_cast<void>(teardown_release.wait(stop));
      return "torn-down";
    }
  };

  auto impl = std::make_shared<ProgressServer>();
  mcp::Server server{"progress", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  const auto host_thread = std::this_thread::get_id();
  std::atomic<int> callback_count{0};
  std::atomic<bool> wrong_thread{false};
  std::vector<mcp_async::ProgressEvent> delivered;
  mcp_async::AsyncMcpExecutor* executor_ptr = nullptr;
  bool reentrant_drain_zero = true;

  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 1,
      .max_pending_progress = 4,
      .on_progress =
          [&](const mcp_async::ProgressEvent& event) {
            if (std::this_thread::get_id() != host_thread) {
              wrong_thread.store(true, std::memory_order_relaxed);
              return;
            }
            callback_count.fetch_add(1, std::memory_order_relaxed);
            delivered.push_back(event);
            // Reentrant drain_progress() inside callback must not deadlock.
            if (executor_ptr != nullptr && executor_ptr->drain_progress() != 0) {
              reentrant_drain_zero = false;
            }
          },
  });
  require(executor.has_value(), "executor create failed");
  executor_ptr = &*executor;

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(
      *provider, "mode coalesce",
      testing::anthropic_tool_stream({
          {.id = "prog-1", .name = "p__burst", .arguments = R"({"mode":"coalesce"})"},
      }));
  enqueue_match(*provider, R"("tool_use_id":"prog-1")",
                testing::anthropic_text_stream("done"));
  enqueue_match(
      *provider, "mode cancel",
      testing::anthropic_tool_stream({
          {.id = "prog-2", .name = "p__burst", .arguments = R"({"mode":"cancel"})"},
      }));
  enqueue_match(
      *provider, "mode teardown",
      testing::anthropic_tool_stream({
          {.id = "prog-3", .name = "p__burst", .arguments = R"({"mode":"teardown"})"},
      }));

  // Part A & B with Harness 1.
  {
    harnesscpp::ToolRegistry tools;
    require(executor->bind_tools(tools, client, {.prefix = "p__"}).has_value(),
            "bind failed");
    auto harness = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"},
        std::move(tools));
    require(harness.has_value(), "Harness create failed");

    // Part A: Coalesced host-thread delivery.
    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "mode coalesce",
                      {.on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "send coalesce failed");

    require(
        pump_until(*harness, nullptr, [&] { return impl->batch_sent.wait_plain(0ms); }),
        "server did not emit progress burst");
    // Give the in-process progress notifications a moment to land in the queue via
    // host polling without calling drain_progress() yet? Wait: in-process loopback
    // delivers notifications synchronously inside progress.report() before batch_sent!
    require(callback_count.load() == 0,
            "user progress callback must never fire on MCP worker/channel thread");
    require(!wrong_thread.load(), "progress callback ran on wrong thread");

    const std::size_t count = executor->drain_progress();
    require(count == 1, "10 reports for one call must coalesce to 1 entry");
    require(delivered.size() == 1, "expected 1 delivered progress event");
    require(delivered[0].turn_id == turn->id(), "progress turn_id mismatch");
    require(delivered[0].call_id == "prog-1", "progress call_id mismatch");
    require(delivered[0].tool_name == "p__burst", "progress tool_name mismatch");
    require(delivered[0].round == 1 && delivered[0].index == 0,
            "progress round/index mismatch");
    require(delivered[0].report.progress == 10.0 &&
                delivered[0].report.total == std::optional<double>{10.0} &&
                delivered[0].report.message == "step-10",
            "coalesced progress must carry the latest report");
    require(reentrant_drain_zero, "reentrant drain_progress must return 0 safely");

    impl->release.open();
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "coalesce turn did not finish");
    require(done->has_value(), "coalesce turn failed");

    // Part B: Suppression on cancellation (progress already queued before cancel).
    delivered.clear();
    auto conv2 = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done2;
    auto turn2 = harness->send(conv2, "mode cancel", {.on_finished = [&](auto res) {
                                 done2.emplace(std::move(res));
                               }});
    require(turn2.has_value(), "send cancel failed");
    require(pump_until(*harness, nullptr,
                       [&] { return impl->cancel_progress_sent.wait_plain(0ms); }),
            "cancel progress was not emitted");
    require(turn2->cancel(), "cancel failed");
    require(executor->drain_progress() == 0 && delivered.empty(),
            "queued progress must be suppressed after cancellation");
    require(pump_until(*harness, &*executor, [&] { return done2.has_value(); }),
            "cancel turn did not finish");
    require(delivered.empty(), "no late progress after cancellation");
  }

  // Part C: Suppression on Harness teardown (progress already queued before
  // ~Harness()).
  {
    delivered.clear();
    {
      harnesscpp::ToolRegistry tools;
      require(executor->bind_tools(tools, client, {.prefix = "p__"}).has_value(),
              "bind teardown failed");
      auto harness = harnesscpp::Harness::create(
          {.base_url = provider->url(), .api_key = "offline", .model = "test"},
          std::move(tools));
      require(harness.has_value(), "Harness teardown create failed");
      auto conv3 = harnesscpp::Conversation::create({});
      auto turn3 = harness->send(conv3, "mode teardown", {});
      require(turn3.has_value(), "send teardown failed");
      require(pump_until(*harness, nullptr,
                         [&] { return impl->teardown_progress_sent.wait_plain(0ms); }),
              "teardown progress was not emitted");
    } // ~Harness() runs while progress is queued and call is in flight.
    require(executor->drain_progress() == 0 && delivered.empty(),
            "queued progress must be suppressed after Harness teardown");
  }

  // Part D: Global max_pending_progress cap across multiple concurrent calls, plus
  // cancelling a turn from inside on_progress without deadlock.
  {
    SignalCounter two_reported;
    Gate release_both;
    struct CapServer {
      SignalCounter* reported;
      Gate* release;
      [[= mcp::tool{"Report once and wait"}]] std::string
          step(std::string tag, mcp::Progress progress, std::stop_token stop) {
        progress.report(1.0, 1.0, tag);
        reported->increment();
        static_cast<void>(release->wait(stop));
        return tag;
      }
    };
    auto cap_impl =
        std::make_shared<CapServer>(CapServer{&two_reported, &release_both});
    mcp::Server cap_server{"cap", "1"};
    cap_server.add(cap_impl);
    auto cap_client_reply =
        mcp::connect(cap_server, {.name = "test", .version = "1", .timeout = 5s});
    require(cap_client_reply.has_value(), "cap connect failed");
    auto cap_client = std::make_shared<mcp::Client>(std::move(*cap_client_reply));

    harnesscpp::Turn* turn_to_cancel = nullptr;
    std::vector<mcp_async::ProgressEvent> cap_events;
    auto cap_exec = mcp_async::AsyncMcpExecutor::create({
        .max_concurrency = 2,
        .max_pending_progress = 1,
        .on_progress =
            [&](const mcp_async::ProgressEvent& event) {
              cap_events.push_back(event);
              if (turn_to_cancel != nullptr) {
                static_cast<void>(turn_to_cancel->cancel());
              }
            },
    });
    require(cap_exec.has_value(), "cap executor create failed");

    harnesscpp::ToolRegistry cap_tools;
    require(cap_exec->bind_tools(cap_tools, cap_client, {.prefix = "c__"}).has_value(),
            "cap bind failed");
    auto cap_provider = testing::ScriptedServer::create();
    require(cap_provider.has_value(), "cap provider create failed");
    enqueue_match(
        *cap_provider, "two progress",
        testing::anthropic_tool_stream({
            {.id = "cp-1", .name = "c__step", .arguments = R"({"tag":"one"})"},
            {.id = "cp-2", .name = "c__step", .arguments = R"({"tag":"two"})"},
        }));

    auto cap_harness = harnesscpp::Harness::create(
        {.base_url = cap_provider->url(), .api_key = "offline", .model = "test"},
        std::move(cap_tools));
    require(cap_harness.has_value(), "cap harness create failed");

    auto cap_conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::Result<harnesscpp::Completion>> cap_done;
    auto cap_turn = cap_harness->send(
        cap_conv, "two progress",
        {.on_finished = [&](auto res) { cap_done.emplace(std::move(res)); }});
    require(cap_turn.has_value(), "cap send failed");
    turn_to_cancel = &*cap_turn;

    require(pump_until(*cap_harness, nullptr, [&] { return two_reported.load() >= 2; }),
            "both concurrent calls did not emit progress");
    // Global cap = 1, so only 1 progress event is retained and delivered, and
    // cancelling the turn from inside on_progress completes cleanly without deadlock.
    require(cap_exec->drain_progress() == 1 && cap_events.size() == 1,
            "max_pending_progress must bound queued entries across calls");
    require(pump_until(*cap_harness, &*cap_exec, [&] { return cap_done.has_value(); }),
            "turn cancelled from on_progress did not finish");
    require(!*cap_done &&
                cap_done->error().category == harnesscpp::ErrorCategory::cancelled,
            "turn cancelled from on_progress must finish cancelled");
  }
  require(!wrong_thread.load(), "progress callback ever ran off host thread");
}

// 6. Opt-in concurrent execution, out-of-order completion preserving provider result
// order and call IDs, and selective serial isolation via concurrent_tools.
void test_opt_in_concurrency_and_out_of_order_completion() {
  struct ParallelServer {
    Gate first_entered;
    Gate release_first;
    Gate serial_first_entered;
    Gate serial_first_release;
    PeakTracker parallel_peak;
    PeakTracker serial_peak;
    SignalCounter read_barrier;

    [[= mcp::tool{"Concurrent independent tool"}]] std::string
        parallel_op(std::string which, std::stop_token stop) {
      parallel_peak.enter();
      std::string out;
      if (which == "first") {
        first_entered.open();
        // Held until the host observes call-2's on_tool_call completion — proves
        // true concurrency AND forces deterministic out-of-order completion!
        const bool ok = release_first.wait(stop);
        out = ok ? "result-first" : "stopped";
      } else if (which == "second") {
        const bool ok = first_entered.wait(stop);
        out = ok ? "result-second" : "stopped";
      } else {
        read_barrier.increment();
        static_cast<void>(read_barrier.wait_at_least(2));
        out = "read-" + which;
      }
      parallel_peak.leave();
      return out;
    }

    [[= mcp::tool{"Mutating tool that must remain serial"}]] std::string
        serial_op(int n, std::stop_token stop) {
      serial_peak.enter();
      if (n == 1) {
        serial_first_entered.open();
        static_cast<void>(serial_first_release.wait(stop));
      }
      serial_peak.leave();
      return "serial-" + std::to_string(n);
    }
  };

  auto impl = std::make_shared<ParallelServer>();
  mcp::Server server{"parallel", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 2,
      .max_pending = 8,
  });
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  require(executor
              ->bind_tools(
                  tools, client,
                  {.prefix = "m__",
                   .allowlist = std::vector<std::string>{"parallel_op", "serial_op"},
                   .concurrent_tools = std::vector<std::string>{"parallel_op"}})
              .has_value(),
          "bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(*provider, "run parallel",
                testing::anthropic_tool_stream({
                    {.id = "call-1",
                     .name = "m__parallel_op",
                     .arguments = R"({"which":"first"})"},
                    {.id = "call-2",
                     .name = "m__parallel_op",
                     .arguments = R"({"which":"second"})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"call-1")",
                testing::anthropic_text_stream("Parallel done."));

  enqueue_match(*provider, "run serial",
                testing::anthropic_tool_stream({
                    {.id = "ser-1", .name = "m__serial_op", .arguments = R"({"n":1})"},
                    {.id = "ser-2", .name = "m__serial_op", .arguments = R"({"n":2})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"ser-1")",
                testing::anthropic_text_stream("Serial done."));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  // Part A: Out-of-order parallel completion.
  auto conv = harnesscpp::Conversation::create({});
  std::vector<std::string> observed_ids;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
  auto turn = harness->send(
      conv, "run parallel",
      {.on_tool_call =
           [&](const harnesscpp::ToolCall& call) { observed_ids.push_back(call.id); },
       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
  require(turn.has_value(), "send parallel failed");
  require(pump_until(*harness, &*executor, [&] { return observed_ids.size() == 1; }),
          "call-2 did not complete while call-1 was held");
  require(observed_ids == std::vector<std::string>{"call-2"},
          "call-2 must complete first while call-1 is held");
  impl->release_first.open();
  require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
          "parallel turn did not finish");
  require(*done && (**done).text == "Parallel done.", "parallel completion mismatch");
  require(impl->parallel_peak.peak.load() == 2,
          "concurrent_tools must overlap up to max_concurrency");
  require(observed_ids == std::vector<std::string>{"call-2", "call-1"},
          "call-2 must complete before call-1");

  const auto requests = provider->requests();
  require(requests.size() == 2, "expected 2 provider requests");
  const auto results = extract_tool_results(requests[1]);
  const std::vector<ResultBlock> expected{
      {"tool_result", "call-1", "result-first", false},
      {"tool_result", "call-2", "result-second", false},
  };
  require(results == expected,
          "provider resend must preserve call-ID order and matched results");

  require(conv.message_count() == 4, "expected 4 committed messages");
  const auto& blocks = conv.messages()[2].content;
  require(blocks.size() == 2, "expected 2 committed tool result blocks");
  require(std::get<harnesscpp::ToolResultBlock>(blocks[0]).tool_call_id == "call-1" &&
              std::get<harnesscpp::ToolResultBlock>(blocks[1]).tool_call_id == "call-2",
          "committed history must preserve provider result ordering");

  // Part B: Tool omitted from concurrent_tools stays serial even with
  // max_concurrency=2.
  auto conv2 = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> done2;
  auto turn2 =
      harness->send(conv2, "run serial",
                    {.on_finished = [&](auto res) { done2.emplace(std::move(res)); }});
  require(turn2.has_value(), "send serial failed");
  require(pump_until(*harness, &*executor,
                     [&] {
                       return impl->serial_first_entered.wait_plain(0ms) &&
                              executor->active_count() == 1 &&
                              executor->pending_count() == 1;
                     }),
          "second serial call must remain queued while first serial call runs");
  impl->serial_first_release.open();
  require(pump_until(*harness, &*executor, [&] { return done2.has_value(); }),
          "serial turn did not finish");
  require(*done2 && (**done2).text == "Serial done.", "serial turn failed");
  require(impl->serial_peak.peak.load() == 1,
          "non-concurrent tool must never overlap even when max_concurrency > 1");
}

// 7. Teardown orders (executor shutdown before Harness, server destroyed right after
// executor shutdown while Harness still lives) and full MCP result/error parity.
void test_teardown_and_result_error_semantics() {
  struct SemanticsServer {
    Gate entered;
    Gate cancelled_on_server;
    std::atomic<int> queued_runs{0};

    [[= mcp::tool{"Returns structured JSON"}]] EchoPayload structured_ok() {
      return {.tag = "ok", .value = 7};
    }

    [[= mcp::tool{"Returns multi-line text"}]] mcp::Content multi_text() {
      return {mcp::TextContent{"line1"}, mcp::TextContent{"line2"}};
    }

    [[= mcp::tool{"Returns empty content"}]] mcp::Content empty_out() { return {}; }

    [[= mcp::tool{"Returns image only"}]] mcp::Content non_text() {
      return {mcp::ImageContent{.data = "AA==", .mime_type = "image/png"}};
    }

    [[= mcp::tool{"Fails with public and private messages"}]] mcp::Result<int>
        fail_tool() {
      return mcp::fail("Public model error", "secret internal stack trace");
    }

    [[= mcp::tool{"Hangs until stopped"}]] std::string hang(std::string which,
                                                            std::stop_token stop) {
      if (which == "second") {
        queued_runs.fetch_add(1, std::memory_order_relaxed);
        return "should-not-run";
      }
      entered.open();
      Gate never;
      static_cast<void>(never.wait(stop));
      if (stop.stop_requested()) {
        cancelled_on_server.open();
      }
      return "stopped";
    }
  };

  // Part A: Result/error semantics parity.
  {
    auto impl = std::make_shared<SemanticsServer>();
    mcp::Server server{"sem", "1"};
    server.add(impl);
    auto client_reply =
        mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
    require(client_reply.has_value(), "connect failed");
    auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

    auto executor = mcp_async::AsyncMcpExecutor::create({.max_concurrency = 1});
    require(executor.has_value(), "executor create failed");

    harnesscpp::ToolRegistry tools;
    require(executor->bind_tools(tools, client, {.prefix = "ns__"}).has_value(),
            "bind failed");

    auto provider = testing::ScriptedServer::create();
    require(provider.has_value(), "ScriptedServer create failed");
    enqueue_match(*provider, "all shapes",
                  testing::anthropic_tool_stream({
                      {.id = "r1", .name = "ns__structured_ok", .arguments = "{}"},
                      {.id = "r2", .name = "ns__multi_text", .arguments = "{}"},
                      {.id = "r3", .name = "ns__empty_out", .arguments = "{}"},
                      {.id = "r4", .name = "ns__non_text", .arguments = "{}"},
                      {.id = "r5", .name = "ns__fail_tool", .arguments = "{}"},
                  }));
    enqueue_match(*provider, R"("tool_use_id":"r1")",
                  testing::anthropic_text_stream("shapes verified"));

    auto harness = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"},
        std::move(tools));
    require(harness.has_value(), "Harness create failed");

    auto conv = harnesscpp::Conversation::create({});
    auto comp = harness->send_and_wait(conv, "all shapes");
    require(comp.has_value() && comp->text == "shapes verified",
            "semantics turn failed");

    const auto requests = provider->requests();
    require(requests.size() == 2, "expected 2 requests");
    const auto results = extract_tool_results(requests[1]);
    const std::vector<ResultBlock> expected{
        {"tool_result", "r1", R"({"tag":"ok","value":7})", false},
        {"tool_result", "r2", "line1\nline2", false},
        {"tool_result", "r3", "{}", false},
        {"tool_result", "r4", "[non-text content omitted]", false},
        {"tool_result", "r5", R"({"error":"Public model error"})", true},
    };
    require(results == expected, "MCP result/error semantics mismatch");
    require(requests[1].body.find("secret internal stack trace") == std::string::npos,
            "private server diagnostic must never leak to provider");
  }

  // Part B: Executor shuts down and mcp::Server is destroyed BEFORE Harness is
  // destroyed — verifies retained clients are released on shutdown() and subsequent
  // calls fail safely.
  {
    auto provider = testing::ScriptedServer::create();
    require(provider.has_value(), "ScriptedServer create failed");
    enqueue_match(
        *provider, "shutdown active",
        testing::anthropic_tool_stream({
            {.id = "h1", .name = "td__hang", .arguments = R"({"which":"first"})"},
            {.id = "h2", .name = "td__hang", .arguments = R"({"which":"second"})"},
        }));
    enqueue_match(*provider, R"("tool_use_id":"h1")",
                  testing::anthropic_text_stream("recovered after shutdown"));
    enqueue_match(
        *provider, "after shutdown",
        testing::anthropic_tool_stream({
            {.id = "h3", .name = "td__hang", .arguments = R"({"which":"third"})"},
        }));
    enqueue_match(*provider, R"("tool_use_id":"h3")",
                  testing::anthropic_text_stream("post-shutdown handled"));

    auto harness = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"});
    require(harness.has_value(), "Harness create failed");

    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    {
      auto impl = std::make_shared<SemanticsServer>();
      mcp::Server server{"td", "1"};
      server.add(impl);
      auto client_reply =
          mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
      require(client_reply.has_value(), "connect failed");
      auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

      auto executor = mcp_async::AsyncMcpExecutor::create({
          .max_concurrency = 1,
          .max_pending = 4,
      });
      require(executor.has_value(), "executor create failed");
      require(executor->bind_tools(harness->tools(), client, {.prefix = "td__"})
                  .has_value(),
              "bind failed");
      client.reset(); // Executor alone retains client now.

      auto turn = harness->send(conv, "shutdown active", {.on_finished = [&](auto res) {
                                  done.emplace(std::move(res));
                                }});
      require(turn.has_value(), "send failed");
      require(pump_until(*harness, &*executor,
                         [&] {
                           return impl->entered.wait_plain(0ms) &&
                                  executor->pending_count() == 1;
                         }),
              "expected h1 active and h2 queued");

      // Shutdown executor while Harness is still alive, then destroy mcp::Server!
      executor->shutdown();
      require(impl->cancelled_on_server.wait_plain(),
              "executor shutdown must cancel in-flight MCP call");
      require(impl->queued_runs.load() == 0,
              "executor shutdown must never run queued calls");
    } // mcp::Server is destroyed here while Harness is STILL ALIVE!

    // Harness still completes the interrupted turn with clean tool errors.
    require(pump_until(*harness, nullptr, [&] { return done.has_value(); }),
            "Harness turn hung after executor shutdown");
    require(*done && (**done).text == "recovered after shutdown",
            "expected turn recovery after executor shutdown");

    // Calling the bound tool again after executor shutdown fails cleanly without UAF.
    auto conv2 = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> post_seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> post_done;
    auto turn2 = harness->send(
        conv2, "after shutdown",
        {.on_tool_call = [&](const harnesscpp::ToolCall& c) { post_seen = c; },
         .on_finished = [&](auto res) { post_done.emplace(std::move(res)); }});
    require(turn2.has_value(), "post-shutdown send failed");
    require(pump_until(*harness, nullptr, [&] { return post_done.has_value(); }),
            "post-shutdown turn hung");
    require(*post_done && post_seen.has_value() && post_seen->is_error,
            "post-shutdown call must fail cleanly");
    require(post_seen->error.has_value() &&
                post_seen->error->message.find("shut down") != std::string::npos,
            "post-shutdown diagnostic missing");
  }

  // Part C: Harness destroyed while an in-flight call is active and another is queued.
  {
    auto impl = std::make_shared<SemanticsServer>();
    mcp::Server server{"td-harness", "1"};
    server.add(impl);
    auto client_reply =
        mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
    require(client_reply.has_value(), "connect failed");
    auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

    auto executor = mcp_async::AsyncMcpExecutor::create({
        .max_concurrency = 1,
        .max_pending = 4,
    });
    require(executor.has_value(), "executor create failed");

    auto provider = testing::ScriptedServer::create();
    require(provider.has_value(), "ScriptedServer create failed");
    enqueue_match(
        *provider, "harness teardown",
        testing::anthropic_tool_stream({
            {.id = "ht1", .name = "ht__hang", .arguments = R"({"which":"first"})"},
            {.id = "ht2", .name = "ht__hang", .arguments = R"({"which":"second"})"},
        }));

    {
      harnesscpp::ToolRegistry tools;
      require(executor->bind_tools(tools, client, {.prefix = "ht__"}).has_value(),
              "bind failed");
      auto harness = harnesscpp::Harness::create(
          {.base_url = provider->url(), .api_key = "offline", .model = "test"},
          std::move(tools));
      require(harness.has_value(), "Harness create failed");

      auto conv = harnesscpp::Conversation::create({});
      auto turn = harness->send(conv, "harness teardown", {});
      require(turn.has_value(), "send failed");
      require(pump_until(*harness, &*executor,
                         [&] {
                           return impl->entered.wait_plain(0ms) &&
                                  executor->pending_count() == 1;
                         }),
              "expected ht1 active and ht2 queued before ~Harness()");
    } // ~Harness() fires stop_token() on both calls.

    require(impl->cancelled_on_server.wait_plain(),
            "~Harness() must cancel in-flight MCP call");
    require(executor->pending_count() == 0, "~Harness() must evict queued MCP calls");
    executor->shutdown();
    require(impl->queued_runs.load() == 0,
            "queued MCP call must never run after ~Harness()");
  }
}

// 8. Overlapping total deadlines across concurrent calls: a shorter deadline
// completing early (disarm) and another shorter deadline expiring both leave a
// longer concurrent call independently usable, with exact per-call association,
// no extra calls, and clean shutdown.
void test_overlapping_total_deadlines() {
  struct OverlapServer {
    Gate long_entered;
    Gate release_long;
    Gate short_complete_entered;
    Gate release_short_complete;
    Gate short_expire_entered;
    Gate short_expire_cancelled;
    std::atomic<int> long_calls{0};
    std::atomic<int> short_complete_calls{0};
    std::atomic<int> short_expire_calls{0};

    [[= mcp::tool{"Gated timed operation"}]] std::string
        timed_op(std::string kind, std::stop_token stop) {
      if (kind == "long") {
        long_calls.fetch_add(1, std::memory_order_relaxed);
        long_entered.open();
        return release_long.wait(stop) ? "long-ok" : "long-stopped";
      }
      if (kind == "short_complete") {
        short_complete_calls.fetch_add(1, std::memory_order_relaxed);
        short_complete_entered.open();
        return release_short_complete.wait(stop) ? "short-ok" : "short-stopped";
      }
      short_expire_calls.fetch_add(1, std::memory_order_relaxed);
      short_expire_entered.open();
      Gate never;
      static_cast<void>(never.wait(stop, 5s));
      if (stop.stop_requested()) {
        short_expire_cancelled.open();
      }
      return "expired";
    }
  };

  auto impl = std::make_shared<OverlapServer>();
  mcp::Server server{"overlap", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 3,
      .max_pending = 4,
  });
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  require(
      executor
          ->bind_tools(
              tools, client,
              {.prefix = "long__", .inactivity_timeout = 0ms, .total_timeout = 5000ms})
          .has_value(),
      "long bind failed");
  require(
      executor
          ->bind_tools(
              tools, client,
              {.prefix = "mid__", .inactivity_timeout = 0ms, .total_timeout = 1500ms})
          .has_value(),
      "mid bind failed");
  require(
      executor
          ->bind_tools(
              tools, client,
              {.prefix = "short__", .inactivity_timeout = 0ms, .total_timeout = 60ms})
          .has_value(),
      "short bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(*provider, "run long",
                testing::anthropic_tool_stream({
                    {.id = "ov-long",
                     .name = "long__timed_op",
                     .arguments = R"({"kind":"long"})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"ov-long")",
                testing::anthropic_text_stream("long finished"));

  enqueue_match(*provider, "run mid",
                testing::anthropic_tool_stream({
                    {.id = "ov-mid",
                     .name = "mid__timed_op",
                     .arguments = R"({"kind":"short_complete"})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"ov-mid")",
                testing::anthropic_text_stream("mid finished"));

  enqueue_match(*provider, "run short",
                testing::anthropic_tool_stream({
                    {.id = "ov-short",
                     .name = "short__timed_op",
                     .arguments = R"({"kind":"short_expire"})"},
                }));
  enqueue_match(*provider, R"("tool_use_id":"ov-short")",
                testing::anthropic_text_stream("short finished"));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  auto long_conv = harnesscpp::Conversation::create({});
  auto mid_conv = harnesscpp::Conversation::create({});
  auto short_conv = harnesscpp::Conversation::create({});

  std::optional<harnesscpp::ToolCall> long_call;
  std::optional<harnesscpp::ToolCall> mid_call;
  std::optional<harnesscpp::ToolCall> short_call;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> long_done;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> mid_done;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> short_done;

  // Start the long-deadline call first so the timer waits on its deadline.
  auto long_turn = harness->send(
      long_conv, "run long",
      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { long_call = c; },
       .on_finished = [&](auto res) { long_done.emplace(std::move(res)); }});
  require(long_turn.has_value(), "send long failed");
  require(pump_until(*harness, &*executor,
                     [&] { return impl->long_entered.wait_plain(0ms); }),
          "long call did not start");

  // Launch mid call first and establish it on the server before starting the short
  // deadline call so the short timer cannot race against mid's provider round-trip.
  auto mid_turn = harness->send(
      mid_conv, "run mid",
      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { mid_call = c; },
       .on_finished = [&](auto res) { mid_done.emplace(std::move(res)); }});
  require(mid_turn.has_value(), "send mid call failed");
  require(pump_until(*harness, &*executor,
                     [&] { return impl->short_complete_entered.wait_plain(0ms); }),
          "mid call did not start concurrently with long");

  auto short_turn = harness->send(
      short_conv, "run short",
      {.on_tool_call = [&](const harnesscpp::ToolCall& c) { short_call = c; },
       .on_finished = [&](auto res) { short_done.emplace(std::move(res)); }});
  require(short_turn.has_value(), "send short call failed");
  require(pump_until(*harness, &*executor,
                     [&] { return impl->short_expire_entered.wait_plain(0ms); }),
          "short call did not start concurrently with long and mid");

  // Complete the mid call early (disarming its earlier deadline) while short expires.
  impl->release_short_complete.open();
  require(pump_until(*harness, &*executor,
                     [&] { return mid_done.has_value() && short_done.has_value(); }),
          "shorter calls did not settle while long remained active");

  require(*mid_done && (**mid_done).text == "mid finished" && mid_call.has_value() &&
              !mid_call->is_error && mid_call->id == "ov-mid" &&
              mid_call->result.text == R"("short-ok")",
          "mid call must succeed independently");
  require(*short_done && (**short_done).text == "short finished" &&
              short_call.has_value() && short_call->is_error &&
              short_call->id == "ov-short" &&
              short_call->result.text ==
                  R"({"error":"tool handler returned an error"})" &&
              short_call->error.has_value() &&
              short_call->error->message.find("total deadline") != std::string::npos,
          "short call must fail with total deadline diagnostic");
  require(impl->short_expire_cancelled.wait_plain(),
          "expired short call must cancel on server");
  require(!long_done.has_value() && !long_call.has_value(),
          "long call must remain unaffected while shorter calls finish and expire");

  // Now release the long call and verify it completes cleanly.
  impl->release_long.open();
  require(pump_until(*harness, &*executor, [&] { return long_done.has_value(); }),
          "long call did not finish after release");
  require(*long_done && (**long_done).text == "long finished" &&
              long_call.has_value() && !long_call->is_error &&
              long_call->id == "ov-long" && long_call->result.text == R"("long-ok")",
          "long call must complete cleanly with its own result");
  require(impl->long_calls.load() == 1 && impl->short_complete_calls.load() == 1 &&
              impl->short_expire_calls.load() == 1,
          "each overlapping timed call must execute exactly once");

  executor->shutdown();
  require(executor->active_count() == 0 && executor->pending_count() == 0,
          "executor must be idle after clean shutdown");
}

// 9. Completed calls must never deliver stale progress even while the turn remains
// active, both when queued before drain_progress() and when already swapped into a
// drain batch before the callback reaches that entry.
void test_completed_call_suppresses_stale_progress() {
  struct StaleProgressServer {
    Gate hold_entered;
    Gate emit_hold_progress;
    Gate hold_progress_sent;
    Gate release_hold;

    Gate first_prog_sent;
    Gate release_first;
    Gate second_prog_sent;
    Gate release_second;

    [[= mcp::tool{"Stale progress test tool"}]] std::string
        op(std::string role, mcp::Progress progress, std::stop_token stop) {
      if (role == "fast_done") {
        progress.report(1.0, 2.0, "fast-stale");
        return "fast-ok";
      }
      if (role == "hold") {
        hold_entered.open();
        if (emit_hold_progress.wait(stop)) {
          progress.report(1.0, 2.0, "hold-live");
          hold_progress_sent.open();
        }
        static_cast<void>(release_hold.wait(stop));
        return "hold-ok";
      }
      if (role == "batch_first") {
        progress.report(1.0, 2.0, "first-live");
        first_prog_sent.open();
        static_cast<void>(release_first.wait(stop));
        return "first-ok";
      }
      // role == "batch_second": wait until batch_first queued first so batch order is
      // deterministically [batch_first, batch_second].
      static_cast<void>(first_prog_sent.wait(stop));
      progress.report(1.0, 2.0, "second-stale");
      second_prog_sent.open();
      static_cast<void>(release_second.wait(stop));
      return "second-ok";
    }
  };

  auto impl = std::make_shared<StaleProgressServer>();
  mcp::Server server{"stale-prog", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  std::vector<mcp_async::ProgressEvent> delivered;
  std::function<void(const mcp_async::ProgressEvent&)> hook;
  auto executor = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 2,
      .max_pending = 4,
      .on_progress =
          [&](const mcp_async::ProgressEvent& event) {
            delivered.push_back(event);
            if (hook) {
              hook(event);
            }
          },
  });
  require(executor.has_value(), "executor create failed");

  harnesscpp::ToolRegistry tools;
  require(executor->bind_tools(tools, client, {.prefix = "sp__"}).has_value(),
          "bind failed");

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(
      *provider, "part one",
      testing::anthropic_tool_stream({
          {.id = "sp-fast", .name = "sp__op", .arguments = R"({"role":"fast_done"})"},
          {.id = "sp-hold", .name = "sp__op", .arguments = R"({"role":"hold"})"},
      }));
  enqueue_match(*provider, R"("tool_use_id":"sp-fast")",
                testing::anthropic_text_stream("part one done"));

  enqueue_match(
      *provider, "part two",
      testing::anthropic_tool_stream({
          {.id = "sp-b1", .name = "sp__op", .arguments = R"({"role":"batch_first"})"},
          {.id = "sp-b2", .name = "sp__op", .arguments = R"({"role":"batch_second"})"},
      }));
  enqueue_match(*provider, R"("tool_use_id":"sp-b1")",
                testing::anthropic_text_stream("part two done"));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(tools));
  require(harness.has_value(), "Harness create failed");

  // Part 1: sp-fast reports progress and completes BEFORE drain_progress() while
  // sp-hold keeps the turn active.
  {
    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> fast_seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "part one",
                      {.on_tool_call =
                           [&](const harnesscpp::ToolCall& c) {
                             if (c.id == "sp-fast") {
                               fast_seen = c;
                             }
                           },
                       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "part one send failed");

    // Pump harness.update() only (do not drain progress yet) until sp-fast succeeded
    // and sp-hold is active.
    require(pump_until(*harness, nullptr,
                       [&] {
                         return fast_seen.has_value() &&
                                impl->hold_entered.wait_plain(0ms);
                       }),
            "sp-fast did not complete while sp-hold stayed active");
    require(!fast_seen->is_error && fast_seen->result.text == R"("fast-ok")",
            "sp-fast should have succeeded");
    require(!done.has_value(), "turn must still be active");

    // Queued progress for the already-completed sp-fast must not be delivered.
    require(executor->drain_progress() == 0 && delivered.empty(),
            "completed call must not deliver stale progress while turn stays active");

    // Live progress from the still-running sp-hold call must still be delivered.
    impl->emit_hold_progress.open();
    require(impl->hold_progress_sent.wait_plain(), "sp-hold did not emit progress");
    require(executor->drain_progress() == 1 && delivered.size() == 1 &&
                delivered[0].call_id == "sp-hold" &&
                delivered[0].report.message == "hold-live",
            "still-running call should deliver live progress");

    impl->release_hold.open();
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "part one turn did not finish");
    require(*done && (**done).text == "part one done", "part one mismatch");
  }

  // Part 2: Coalesced entry already swapped into a drain_progress() batch must be
  // suppressed if its call completes before the callback reaches it.
  {
    delivered.clear();
    bool second_completed_during_callback = false;
    hook = [&](const mcp_async::ProgressEvent& event) {
      if (event.call_id == "sp-b1") {
        impl->release_second.open();
        // Wait until sp-b2's worker has finished execute_job (active_count drops 2->1).
        const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
        while (executor->active_count() > 1 &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::yield();
        }
        second_completed_during_callback = (executor->active_count() == 1);
      }
    };

    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "part two",
                      {.on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "part two send failed");

    require(pump_until(*harness, nullptr,
                       [&] { return impl->second_prog_sent.wait_plain(0ms); }),
            "both batch progress reports were not queued");
    require(executor->active_count() == 2, "expected both batch calls active");

    // Both sp-b1 and sp-b2 are in progress_queue_ and swapped into one drain batch.
    // sp-b1's callback lets sp-b2 complete before drain_progress() advances to sp-b2.
    const std::size_t count = executor->drain_progress();
    hook = nullptr;
    require(second_completed_during_callback,
            "sp-b2 did not finish during sp-b1 callback");
    require(count == 1 && delivered.size() == 1 && delivered[0].call_id == "sp-b1",
            "entry already in drain batch must be suppressed once its call completes");

    impl->release_first.open();
    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "part two turn did not finish");
    require(*done && (**done).text == "part two done", "part two mismatch");
  }
}

// 10. Callback-initiated shutdown and replacement of AsyncMcpExecutor inside
// drain_progress() keeps State alive through return, halts remaining old deliveries,
// and leaves the replacement executor usable.
void test_callback_shutdown_and_executor_replacement() {
  struct ReplaceServer {
    SignalCounter batch_reported;
    Gate release_old;
    Gate new_reported;
    Gate release_new;

    [[= mcp::tool{"Progress emitter"}]] std::string
        work(std::string tag, mcp::Progress progress, std::stop_token stop) {
      progress.report(1.0, 2.0, tag);
      if (tag == "new-call") {
        new_reported.open();
        static_cast<void>(release_new.wait(stop));
        return "new-ok";
      }
      batch_reported.increment();
      static_cast<void>(release_old.wait(stop));
      return tag;
    }
  };

  auto impl = std::make_shared<ReplaceServer>();
  mcp::Server server{"replace", "1"};
  server.add(impl);
  auto client_reply =
      mcp::connect(server, {.name = "test", .version = "1", .timeout = 5s});
  require(client_reply.has_value(), "connect failed");
  auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

  auto provider = testing::ScriptedServer::create();
  require(provider.has_value(), "ScriptedServer create failed");
  enqueue_match(
      *provider, "old batch",
      testing::anthropic_tool_stream({
          {.id = "old-1", .name = "r__work", .arguments = R"({"tag":"old-1"})"},
          {.id = "old-2", .name = "r__work", .arguments = R"({"tag":"old-2"})"},
      }));
  enqueue_match(
      *provider, "new turn",
      testing::anthropic_tool_stream({
          {.id = "new-1", .name = "r2__work", .arguments = R"({"tag":"new-call"})"},
      }));
  enqueue_match(*provider, R"("tool_use_id":"new-1")",
                testing::anthropic_text_stream("replacement ok"));

  const auto host_thread = std::this_thread::get_id();
  std::vector<mcp_async::ProgressEvent> old_events;
  std::vector<mcp_async::ProgressEvent> new_events;
  bool replacement_created = false;
  bool new_on_host = true;

  std::optional<mcp_async::AsyncMcpExecutor> executor;
  std::optional<harnesscpp::Harness> harness;

  auto created = mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 2,
      .max_pending = 4,
      .on_progress =
          [&](const mcp_async::ProgressEvent& event) {
            old_events.push_back(event);
            // Drop every external reference to the old State (both Harness tool
            // registrations and executor's own state_) by destroying old Harness and
            // move-assigning a replacement executor in place.
            harness.reset();
            auto replacement = mcp_async::AsyncMcpExecutor::create({
                .max_concurrency = 1,
                .max_pending = 4,
                .on_progress =
                    [&](const mcp_async::ProgressEvent& next_event) {
                      new_on_host =
                          new_on_host && (std::this_thread::get_id() == host_thread);
                      new_events.push_back(next_event);
                    },
            });
            replacement_created = replacement.has_value();
            if (replacement) {
              *executor = std::move(*replacement);
            }
          },
  });
  require(created.has_value(), "initial executor create failed");
  executor.emplace(std::move(*created));

  {
    harnesscpp::ToolRegistry tools;
    require(executor->bind_tools(tools, client, {.prefix = "r__"}).has_value(),
            "old bind failed");
    auto h = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"},
        std::move(tools));
    require(h.has_value(), "old harness create failed");
    harness.emplace(std::move(*h));
  }

  auto old_conv = harnesscpp::Conversation::create({});
  auto old_turn = harness->send(old_conv, "old batch", {});
  require(old_turn.has_value(), "old send failed");
  require(
      pump_until(*harness, nullptr, [&] { return impl->batch_reported.load() >= 2; }),
      "expected 2 progress events queued before drain");

  // Callback shuts down and replaces *executor on the first event; the second event in
  // the swapped batch must not be delivered and State must stay valid until return.
  const std::size_t delivered_count = executor->drain_progress();
  require(replacement_created, "replacement executor creation failed");
  require(delivered_count == 1 && old_events.size() == 1,
          "old executor must stop delivering remaining batch entries on shutdown");
  require(!harness.has_value(), "old harness should have been destroyed by callback");

  // Verify the replacement executor is fully usable for new tools, progress, and turns.
  harnesscpp::ToolRegistry new_tools;
  require(executor->bind_tools(new_tools, client, {.prefix = "r2__"}).has_value(),
          "replacement bind failed");
  auto new_harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test"},
      std::move(new_tools));
  require(new_harness.has_value(), "new harness create failed");

  auto new_conv = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> new_done;
  auto new_turn = new_harness->send(
      new_conv, "new turn",
      {.on_finished = [&](auto res) { new_done.emplace(std::move(res)); }});
  require(new_turn.has_value(), "new send failed");
  require(pump_until(*new_harness, nullptr,
                     [&] { return impl->new_reported.wait_plain(0ms); }),
          "replacement call did not emit progress");
  require(executor->drain_progress() == 1 && new_events.size() == 1 &&
              new_events[0].call_id == "new-1" &&
              new_events[0].report.message == "new-call" && new_on_host,
          "replacement executor did not deliver progress on host thread");

  impl->release_new.open();
  require(pump_until(*new_harness, &*executor, [&] { return new_done.has_value(); }),
          "replacement turn did not finish");
  require(*new_done && (**new_done).text == "replacement ok",
          "replacement turn completion mismatch");
  executor->shutdown();
}

// 11. Delayed-flush MCP transport returning late progress and a late successful
// response after (A) total deadline expiry (including pre-expiry progress already
// swapped into a drain batch) and (B) executor shutdown with a surviving Harness
// (preserving an already-completed call).
void test_delayed_transport_deadline_and_shutdown() {
  struct DelayedControl {
    Gate long_entered;
    Gate long_release;
    Gate short_entered;
    Gate short_release;
    std::atomic<bool> wait_for_long_before_short_pre{false};
    std::atomic<bool> emit_short_pre_progress{false};
    std::atomic<bool> emit_short_late_progress{false};
    std::atomic<int> delayed_calls{0};
    std::atomic<int> fast_calls{0};
  };

  class DelayedFlushChannel final : public mcp::Channel {
  public:
    DelayedFlushChannel(const mcp::Server& server,
                        std::shared_ptr<DelayedControl> control)
        : connection_(server), control_(std::move(control)) {}

    mcp::Reply<void> open(mcp::Incoming& incoming) override {
      incoming_ = &incoming;
      return {};
    }

    mcp::Reply<void> send(const mcp::Outgoing& msg) override {
      if (msg.method != "tools/call" || msg.name == "fast_ok") {
        if (msg.method == "tools/call" && msg.name == "fast_ok") {
          control_->fast_calls.fetch_add(1, std::memory_order_relaxed);
        }
        std::optional<std::string> reply;
        {
          const std::scoped_lock lock{conn_mutex_};
          reply = connection_.handle(msg.message);
        }
        if (reply && incoming_) {
          incoming_->message(*reply);
        }
        return {};
      }

      const std::string id_text{msg.id};
      const auto emit_progress = [&](const double progress,
                                     const std::string_view label) {
        if (incoming_ != nullptr && !id_text.empty()) {
          incoming_->message(
              R"({"jsonrpc":"2.0","method":"notifications/progress","params":{"progressToken":)" +
              id_text + R"(,"progress":)" + std::to_string(progress) +
              R"(,"total":2,"message":")" + std::string{label} + R"("}})");
        }
      };

      if (msg.name == "long_hold") {
        emit_progress(1.0, "long-pre");
        control_->long_entered.open();
        static_cast<void>(control_->long_release.wait_plain());
        std::optional<std::string> reply;
        {
          const std::scoped_lock lock{conn_mutex_};
          reply = connection_.handle(msg.message);
        }
        if (reply && incoming_) {
          incoming_->message(*reply);
        }
        return {};
      }

      // msg.name == "delayed_ok": simulates a transport that delays flushing until
      // after a cooperative stop/deadline/shutdown, then delivers late progress and
      // a late successful response.
      control_->delayed_calls.fetch_add(1, std::memory_order_relaxed);
      if (control_->wait_for_long_before_short_pre.load(std::memory_order_acquire)) {
        static_cast<void>(control_->long_entered.wait_plain());
      }
      if (control_->emit_short_pre_progress.load(std::memory_order_acquire)) {
        emit_progress(1.0, "short-pre");
      }
      control_->short_entered.open();
      static_cast<void>(control_->short_release.wait_plain());
      if (control_->emit_short_late_progress.load(std::memory_order_acquire)) {
        emit_progress(2.0, "late-after-stop");
      }
      std::optional<std::string> reply;
      {
        const std::scoped_lock lock{conn_mutex_};
        reply = connection_.handle(msg.message);
      }
      if (reply && incoming_) {
        incoming_->message(*reply);
      }
      return {};
    }

    bool abandon(std::string_view) override { return false; }

    void close() override {
      control_->long_release.open();
      control_->short_release.open();
      incoming_ = nullptr;
    }

  private:
    std::mutex conn_mutex_{};
    mcp::Connection connection_;
    std::shared_ptr<DelayedControl> control_;
    mcp::Incoming* incoming_{nullptr};
  };

  struct DelayedServer {
    [[= mcp::tool{"Returns immediately"}]] std::string fast_ok() { return "fast-ok"; }
    [[= mcp::tool{"Long gated call"}]] std::string long_hold() { return "long-ok"; }
    [[= mcp::tool{"Delayed flush call"}]] std::string delayed_ok() {
      return "delayed-success";
    }
  };

  // Part A (B5): Delayed transport flushes late progress + late success AFTER total
  // deadline expiry; both pre-expiry batched progress and post-expiry progress must
  // be suppressed and the call must fail with total deadline (distinct from
  // inactivity) with no retries.
  {
    auto impl = std::make_shared<DelayedServer>();
    mcp::Server server{"delayed-b5", "1"};
    server.add(impl);
    auto control = std::make_shared<DelayedControl>();
    control->wait_for_long_before_short_pre.store(true, std::memory_order_release);
    control->emit_short_pre_progress.store(true, std::memory_order_release);

    auto client_reply =
        mcp::Client::open(std::make_unique<DelayedFlushChannel>(server, control),
                          {.name = "test", .version = "1", .timeout = 5s});
    require(client_reply.has_value(), "DelayedFlushChannel open failed (B5)");
    auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

    std::vector<mcp_async::ProgressEvent> delivered;
    std::chrono::steady_clock::time_point expire_target{};
    auto executor = mcp_async::AsyncMcpExecutor::create({
        .max_concurrency = 2,
        .max_pending = 4,
        .on_progress =
            [&](const mcp_async::ProgressEvent& event) {
              delivered.push_back(event);
              if (event.call_id == "dt-long") {
                // Wait past dt-short's 50ms total deadline before drain_progress()
                // advances to dt-short's pre-expiry entry in the same batch.
                std::mutex m;
                std::condition_variable cv;
                std::unique_lock lk{m};
                cv.wait_until(lk, expire_target);
              }
            },
    });
    require(executor.has_value(), "executor create failed (B5)");

    harnesscpp::ToolRegistry tools;
    require(executor
                ->bind_tools(tools, client,
                             {.prefix = "long__",
                              .allowlist = std::vector<std::string>{"long_hold"},
                              .inactivity_timeout = 5000ms,
                              .total_timeout = 5000ms})
                .has_value(),
            "long bind failed (B5)");
    require(executor
                ->bind_tools(tools, client,
                             {.prefix = "short__",
                              .allowlist = std::vector<std::string>{"delayed_ok"},
                              .inactivity_timeout = 5000ms,
                              .total_timeout = 50ms})
                .has_value(),
            "short bind failed (B5)");

    auto provider = testing::ScriptedServer::create();
    require(provider.has_value(), "ScriptedServer create failed (B5)");
    enqueue_match(
        *provider, "delayed deadline",
        testing::anthropic_tool_stream({
            {.id = "dt-long", .name = "long__long_hold", .arguments = "{}"},
            {.id = "dt-short", .name = "short__delayed_ok", .arguments = "{}"},
        }));
    enqueue_match(*provider, R"("tool_use_id":"dt-long")",
                  testing::anthropic_text_stream("b5 verified"));

    auto harness = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"},
        std::move(tools));
    require(harness.has_value(), "Harness create failed (B5)");

    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> long_seen;
    std::optional<harnesscpp::ToolCall> short_seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> done;
    auto turn =
        harness->send(conv, "delayed deadline",
                      {.on_tool_call =
                           [&](const harnesscpp::ToolCall& c) {
                             if (c.id == "dt-long") {
                               long_seen = c;
                             } else if (c.id == "dt-short") {
                               short_seen = c;
                             }
                           },
                       .on_finished = [&](auto res) { done.emplace(std::move(res)); }});
    require(turn.has_value(), "send failed (B5)");

    require(pump_until(*harness, nullptr,
                       [&] { return control->short_entered.wait_plain(0ms); }),
            "delayed_ok did not enter transport (B5)");
    expire_target = std::chrono::steady_clock::now() + 75ms;

    // Drain swaps [dt-long, dt-short]; dt-long's callback lets dt-short's 50ms total
    // deadline pass, so dt-short's already-batched entry must be suppressed.
    require(executor->drain_progress() == 1 && delivered.size() == 1 &&
                delivered[0].call_id == "dt-long",
            "expired call's pre-expiry progress in drain batch must be suppressed");

    // Flush late progress + late successful response after expiry.
    control->emit_short_late_progress.store(true, std::memory_order_release);
    control->short_release.open();
    control->long_release.open();

    require(pump_until(*harness, &*executor, [&] { return done.has_value(); }),
            "B5 turn did not finish");
    require(*done && (**done).text == "b5 verified", "B5 completion mismatch");
    require(long_seen.has_value() && !long_seen->is_error &&
                long_seen->result.text == R"("long-ok")",
            "long call must still succeed in B5");
    require(short_seen.has_value() && short_seen->is_error,
            "expired delayed call must fail even when transport flushes success");
    require(short_seen->result.text == R"({"error":"tool handler returned an error"})",
            "B5 must send generic model error without leaking host diagnostics");
    require(
        short_seen->error.has_value() &&
            short_seen->error->message.find("total deadline") != std::string::npos &&
            short_seen->error->message.find("inactivity") == std::string::npos,
        "B5 host diagnostic must identify total deadline distinctly from inactivity");
    require(delivered.size() == 1,
            "no late progress may be delivered after total deadline expiry");
    require(control->delayed_calls.load() == 1, "B5 call must not be retried");
  }

  // Part B (B6): Executor shuts down while a delayed transport call is still running
  // (3s deadline) and later flushes late progress + late success; surviving Harness
  // must preserve an already-completed call and settle the interrupted call with a
  // host-only shutdown error.
  {
    auto impl = std::make_shared<DelayedServer>();
    mcp::Server server{"delayed-b6", "1"};
    server.add(impl);
    auto control = std::make_shared<DelayedControl>();

    auto client_reply =
        mcp::Client::open(std::make_unique<DelayedFlushChannel>(server, control),
                          {.name = "test", .version = "1", .timeout = 5s});
    require(client_reply.has_value(), "DelayedFlushChannel open failed (B6)");
    auto client = std::make_shared<mcp::Client>(std::move(*client_reply));

    // Sentinel inside on_progress releases the delayed transport flush right after
    // shutdown() marks still-running calls as shut down and drops progress_callback_.
    struct FlushOnShutdown {
      explicit FlushOnShutdown(std::shared_ptr<DelayedControl> c)
          : control(std::move(c)) {}
      FlushOnShutdown(const FlushOnShutdown&) = delete;
      FlushOnShutdown& operator=(const FlushOnShutdown&) = delete;
      ~FlushOnShutdown() {
        control->emit_short_late_progress.store(true, std::memory_order_release);
        control->short_release.open();
      }
      std::shared_ptr<DelayedControl> control;
    };

    std::vector<mcp_async::ProgressEvent> delivered;
    auto sentinel = std::make_shared<FlushOnShutdown>(control);
    auto executor = mcp_async::AsyncMcpExecutor::create({
        .max_concurrency = 2,
        .max_pending = 4,
        .on_progress =
            [&delivered, sentinel = std::move(sentinel)](
                const mcp_async::ProgressEvent& event) { delivered.push_back(event); },
    });
    require(executor.has_value(), "executor create failed (B6)");

    harnesscpp::ToolRegistry tools;
    require(executor
                ->bind_tools(
                    tools, client,
                    {.prefix = "sd__",
                     .allowlist = std::vector<std::string>{"fast_ok", "delayed_ok"},
                     .inactivity_timeout = 5000ms,
                     .total_timeout = 3000ms})
                .has_value(),
            "bind failed (B6)");

    auto provider = testing::ScriptedServer::create();
    require(provider.has_value(), "ScriptedServer create failed (B6)");
    enqueue_match(*provider, "delayed shutdown",
                  testing::anthropic_tool_stream({
                      {.id = "sd-done", .name = "sd__fast_ok", .arguments = "{}"},
                      {.id = "sd-run", .name = "sd__delayed_ok", .arguments = "{}"},
                  }));
    enqueue_match(*provider, R"("tool_use_id":"sd-done")",
                  testing::anthropic_text_stream("b6 verified"));

    auto harness = harnesscpp::Harness::create(
        {.base_url = provider->url(), .api_key = "offline", .model = "test"},
        std::move(tools));
    require(harness.has_value(), "Harness create failed (B6)");

    auto conv = harnesscpp::Conversation::create({});
    std::optional<harnesscpp::ToolCall> done_seen;
    std::optional<harnesscpp::ToolCall> run_seen;
    std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
    auto turn = harness->send(
        conv, "delayed shutdown",
        {.on_tool_call =
             [&](const harnesscpp::ToolCall& c) {
               if (c.id == "sd-done") {
                 done_seen = c;
               } else if (c.id == "sd-run") {
                 run_seen = c;
               }
             },
         .on_finished = [&](auto res) { finished.emplace(std::move(res)); }});
    require(turn.has_value(), "send failed (B6)");

    // Wait until sd-done has already completed AND sd-run is in flight in the delayed
    // transport before initiating shutdown on the surviving Harness.
    require(pump_until(*harness, nullptr,
                       [&] {
                         return done_seen.has_value() &&
                                control->short_entered.wait_plain(0ms) &&
                                executor->active_count() == 1;
                       }),
            "expected sd-done completed and sd-run in flight before shutdown");
    require(!run_seen.has_value() && executor->active_count() == 1,
            "sd-run must remain blocked in transport until shutdown begins");

    executor->shutdown();

    require(pump_until(*harness, &*executor, [&] { return finished.has_value(); }),
            "surviving Harness turn did not finish after shutdown");
    require(*finished && (**finished).text == "b6 verified", "B6 completion mismatch");
    require(done_seen.has_value() && !done_seen->is_error &&
                done_seen->result.text == R"("fast-ok")",
            "already-completed call must be preserved across shutdown");
    require(run_seen.has_value() && run_seen->is_error,
            "call running at shutdown must fail even if delayed transport returns ok");
    require(run_seen->result.text == R"({"error":"tool handler returned an error"})",
            "B6 must send generic model error without leaking host diagnostics");
    require(run_seen->error.has_value() &&
                run_seen->error->message.find("shut down") != std::string::npos,
            "B6 host diagnostic must report executor shutdown");
    require(delivered.empty(), "no late progress may be published after shutdown");
    require(control->fast_calls.load() == 1 && control->delayed_calls.load() == 1,
            "B6 calls must each execute exactly once");

    const auto requests = provider->requests();
    require(requests.size() == 2, "expected 2 provider requests in B6");
    const auto results = extract_tool_results(requests[1]);
    const std::vector<ResultBlock> expected{
        {"tool_result", "sd-done", "fast-ok", false},
        {"tool_result", "sd-run", R"({"error":"tool handler returned an error"})",
         true},
    };
    require(results == expected, "B6 provider tool results mismatch");
    require(requests[1].body.find("delayed-success") == std::string::npos &&
                requests[1].body.find("shut down") == std::string::npos,
            "late success or host shutdown diagnostic must never reach provider");
  }
}

} // namespace

int main() {
  struct TestCase {
    std::string_view name;
    void (*fn)();
  };
  const TestCase cases[] = {
      {"slow_call_and_other_conversation_progress",
       &test_slow_call_and_other_conversation_progress},
      {"admission_limits_and_queue_bounds", &test_admission_limits_and_queue_bounds},
      {"cancel_in_flight_and_queued_work", &test_cancel_in_flight_and_queued_work},
      {"inactivity_vs_total_deadline_and_no_retry",
       &test_inactivity_vs_total_deadline_and_no_retry},
      {"progress_host_thread_coalescing_and_suppression",
       &test_progress_host_thread_coalescing_and_suppression},
      {"opt_in_concurrency_and_out_of_order_completion",
       &test_opt_in_concurrency_and_out_of_order_completion},
      {"teardown_and_result_error_semantics",
       &test_teardown_and_result_error_semantics},
      {"overlapping_total_deadlines", &test_overlapping_total_deadlines},
      {"completed_call_suppresses_stale_progress",
       &test_completed_call_suppresses_stale_progress},
      {"callback_shutdown_and_executor_replacement",
       &test_callback_shutdown_and_executor_replacement},
      {"delayed_transport_deadline_and_shutdown",
       &test_delayed_transport_deadline_and_shutdown},
  };

  for (const auto& tc : cases) {
    try {
      tc.fn();
      std::cout << "[PASS] " << tc.name << '\n';
    } catch (const std::exception& ex) {
      std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << '\n';
      return 1;
    }
  }
  return 0;
}
