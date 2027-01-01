// Run MCP tools off Harness::update() with host-thread progress delivery while
// an unrelated conversation completes concurrently.
#include "async_mcp_tools.hpp"

#include <atomic>
#include <chrono>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

struct Stock {
  std::string sku;
  int reserved;
};

class AsyncStore {
public:
  [[= mcp::tool{"Read reservations for a product"}]] mcp::Result<Stock>
      lookup(std::string sku, mcp::Progress progress, std::stop_token stop) const {
    if (stop.stop_requested()) {
      return mcp::fail("Cancelled");
    }
    progress.report(1.0, 2.0, "checking inventory");
    if (sku != "lamp") {
      return mcp::fail("Unknown product", "private inventory diagnostic");
    }
    progress.report(2.0, 2.0, "inventory ready");
    return Stock{.sku = std::move(sku), .reserved = reserved_.load()};
  }

  [[= mcp::tool{"Reserve lamps"}]] mcp::Content
      reserve([[= mcp::range{.min = 1, .max = 10}]] int units) {
    reserved_ += units;
    return {mcp::TextContent{"Reserved"}};
  }

  [[= mcp::tool{"Clear reservations"}]] void clear() { reserved_ = 0; }

private:
  std::atomic<int> reserved_{0};
};

[[= schemacpp::tool{"Get the local pickup location"}]] std::string pickup() {
  return "Front desk";
}

int run(mcp::Reply<mcp::Client> opened) {
  if (!opened) {
    std::cerr << opened.error().message << '\n';
    return 1;
  }

  const auto host_thread = std::this_thread::get_id();
  std::vector<harnesscpp::mcp_async::ProgressEvent> progress_log;
  bool progress_on_host = true;

  auto executor = harnesscpp::mcp_async::AsyncMcpExecutor::create({
      .max_concurrency = 2,
      .max_pending = 8,
      .on_progress =
          [&](const harnesscpp::mcp_async::ProgressEvent& event) {
            progress_on_host =
                progress_on_host && (std::this_thread::get_id() == host_thread);
            progress_log.push_back(event);
          },
  });
  if (!executor) {
    std::cerr << harnesscpp::describe(executor.error()) << '\n';
    return 1;
  }

  harnesscpp::ToolRegistry tools;
  if (auto local = tools.add<^^pickup>(); !local) {
    std::cerr << harnesscpp::describe(local.error()) << '\n';
    return 1;
  }
  if (auto bound = executor->bind_tools(
          tools, std::make_shared<mcp::Client>(std::move(*opened)),
          {
              .prefix = "store__",
              .allowlist = std::vector<std::string>{"lookup", "reserve"},
              .concurrent_tools = std::vector<std::string>{"lookup"},
              .inactivity_timeout = 5s,
              .total_timeout = 15s,
          });
      !bound) {
    std::cerr << harnesscpp::describe(bound.error()) << '\n';
    return 1;
  }

  namespace testing = harnesscpp::testing;
  auto provider = testing::ScriptedServer::create();
  if (!provider) {
    std::cerr << harnesscpp::describe(provider.error()) << '\n';
    return 1;
  }
  auto enqueue = [&](std::string match, std::string stream) {
    testing::ScriptedResponse response;
    response.match = std::move(match);
    response.body_chunks.push_back(std::move(stream));
    provider->enqueue(std::move(response));
  };

  enqueue(
      "Reserve a lamp",
      testing::anthropic_tool_stream({
          {.id = "res-1", .name = "store__reserve", .arguments = R"({"units":1})"},
          {.id = "chk-1", .name = "store__lookup", .arguments = R"({"sku":"lamp"})"},
          {.id = "loc-1", .name = "pickup", .arguments = "{}"},
      }));
  enqueue(
      R"("tool_use_id":"res-1")",
      testing::anthropic_text_stream("Lamp reserved for pickup at the front desk."));
  enqueue("Quick ping", testing::anthropic_text_stream("Pong."));

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test-model"},
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  auto store_conv = harnesscpp::Conversation::create({});
  auto side_conv = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> store_done;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> side_done;

  auto store_turn = harness->send(
      store_conv, "Reserve a lamp",
      {.on_finished = [&](auto result) { store_done.emplace(std::move(result)); }});
  auto side_turn = harness->send(
      side_conv, "Quick ping",
      {.on_finished = [&](auto result) { side_done.emplace(std::move(result)); }});
  if (!store_turn || !side_turn) {
    std::cerr << "Failed to start turns\n";
    return 1;
  }

  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while ((!store_turn->finished() || !side_turn->finished()) &&
         std::chrono::steady_clock::now() < deadline) {
    executor->drain_progress();
    static_cast<void>(harness->update());
    std::this_thread::yield();
  }
  executor->drain_progress();

  if (!progress_on_host || !store_done || !*store_done || !side_done || !*side_done) {
    std::cerr << "Async MCP example failed\n";
    return 1;
  }
  if ((*store_done)->tool_call_count != 3 || (*side_done)->text != "Pong.") {
    std::cerr << "Unexpected async MCP exchange\n";
    return 1;
  }
  std::cout << (*side_done)->text << '\n' << (*store_done)->text << '\n';
  return 0;
}

} // namespace

int main(int argc, char* argv[]) {
  const std::string_view mode = argc > 1 ? argv[1] : "";
  const mcp::ClientOptions options{
      .name = "async-example", .version = "1", .timeout = 5s};
  if (argc == 2 && mode == "--stdio") {
    return run(mcp::launch({.command = argv[0], .arguments = {"--serve"}}, options));
  }

  mcp::Server server{"async-store", "1"};
  server.add(std::make_shared<AsyncStore>());
  if (argc == 2 && mode == "--serve") {
    return mcp::serve_stdio(server);
  }
  if (argc != 1) {
    std::cerr << "Usage: mcp_async_tools [--stdio]\n";
    return 1;
  }
  return run(mcp::connect(server, options));
}
