// Run the same scripted turn against an in-process or stdio MCP server.
#include <atomic>
#include <chrono>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <mcp/bind_tools.hpp>
#include <mcp/stdio.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

bool verify_exchange(const std::vector<harnesscpp::testing::CapturedRequest>& requests);

namespace {

struct Stock {
  int reserved;
};

class Store {
public:
  [[= mcp::tool{"Read reservations for a product"}]] mcp::Result<Stock>
      lookup(std::string sku) const {
    if (sku != "lamp") {
      return mcp::fail("Unknown product", "private inventory diagnostic");
    }
    return Stock{reserved_.load()};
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

// A per-call policy. The exposed name includes the host's prefix.
std::optional<harnesscpp::ToolRejection> admit(const harnesscpp::ToolRequest& request) {
  if (request.context.tool_name == "store__reserve") {
    struct Reservation {
      int units;
    };
    const auto order = schemacpp::decode<Reservation>(request.arguments);
    if (!order || order->units != 1) {
      return harnesscpp::ToolRejection{"Only one lamp per request"};
    }
  }
  return std::nullopt;
}

int run(mcp::Reply<mcp::Client> opened) {
  if (!opened) {
    std::cerr << opened.error().message << '\n';
    return 1;
  }
  auto batch =
      mcp::bind_tools(std::make_shared<mcp::Client>(std::move(*opened)),
                      {.prefix = "store__",
                       .allowlist = std::vector<std::string>{"lookup", "reserve"},
                       .call_options = {.timeout = 5s}});
  if (!batch) {
    std::cerr << batch.error().message << '\n';
    return 1;
  }
  harnesscpp::ToolRegistry tools;
  if (auto local = tools.add<^^pickup>(); !local) {
    std::cerr << harnesscpp::describe(local.error()) << '\n';
    return 1;
  }
  if (auto added = tools.add(std::move(*batch)); !added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  // Only the provider replies are scripted. All tool calls use the real registry.
  namespace testing = harnesscpp::testing;
  auto provider = testing::ScriptedServer::create();
  if (!provider) {
    std::cerr << harnesscpp::describe(provider.error()) << '\n';
    return 1;
  }
  provider->enqueue(
      {.body_chunks = {testing::anthropic_tool_stream({
           {.id = "denied", .name = "store__reserve", .arguments = R"({"units":2})"},
           {.id = "local", .name = "pickup", .arguments = "{}"},
       })}});
  provider->enqueue(
      {.body_chunks = {testing::anthropic_tool_stream({
           {.id = "approved", .name = "store__reserve", .arguments = R"({"units":1})"},
       })}});
  provider->enqueue(
      {.body_chunks = {testing::anthropic_tool_stream({
           {.id = "stock", .name = "store__lookup", .arguments = R"({"sku":"lamp"})"},
           {.id = "missing",
            .name = "store__lookup",
            .arguments = R"({"sku":"chair"})"},
       })}});
  provider->enqueue({.body_chunks = {testing::anthropic_text_stream(
                         "One lamp reserved for pickup at the front desk.")}});

  auto harness = harnesscpp::Harness::create(
      {.base_url = provider->url(), .api_key = "offline", .model = "test-model"},
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }
  auto conversation = harnesscpp::Conversation::create({});
  std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;
  auto turn = harness->send(
      conversation, "Reserve lamps and check the stock.",
      {
          .on_tool_request = admit,
          .on_finished = [&](auto result) { outcome.emplace(std::move(result)); },
      });
  if (!turn) {
    std::cerr << harnesscpp::describe(turn.error()) << '\n';
    return 1;
  }
  while (!turn->finished()) {
    harness->update();
    std::this_thread::sleep_for(1ms);
  }
  if (!outcome || !*outcome) {
    std::cerr << (outcome ? harnesscpp::describe(outcome->error()) : "No completion")
              << '\n';
    return 1;
  }
  const auto& reply = **outcome;
  if (reply.tool_call_count != 5 || reply.rejected_tool_call_count != 1 ||
      !verify_exchange(provider->requests())) {
    std::cerr << "Unexpected scripted exchange\n";
    return 1;
  }
  std::cout << reply.text << '\n';
  return 0;
}

} // namespace

int main(int argc, char* argv[]) {
  const std::string_view mode = argc > 1 ? argv[1] : "";
  const mcp::ClientOptions options{.name = "example", .version = "1", .timeout = 5s};
  if (argc == 2 && mode == "--stdio") {
    return run(mcp::launch({.command = argv[0], .arguments = {"--serve"}}, options));
  }

  // The loopback server must outlive the client retained by the tools.
  mcp::Server server{"store", "1"};
  server.add(std::make_shared<Store>());
  if (argc == 2 && mode == "--serve") {
    return mcp::serve_stdio(server);
  }
  if (argc != 1) {
    std::cerr << "Usage: mcp_tools [--stdio]\n";
    return 1;
  }
  return run(mcp::connect(server, options));
}
