// Run deferred tools without blocking Harness::update(), offline on loopback.
// Demonstrates both an off-thread background job and host-loop human approval while
// another conversation completes a turn in parallel.

#include <chrono>
#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

struct RouteArgs {
  std::string destination;
};

struct RouteResult {
  bool reachable;
  std::int32_t minutes;
};

struct PurchaseArgs {
  std::string item;
  std::int32_t gold;
};

struct PurchaseResult {
  bool approved;
  std::string receipt;
};

struct PendingApproval {
  PurchaseArgs args;
  harnesscpp::ToolReply<PurchaseResult> reply;
};

} // namespace

int main() {
  namespace testing = harnesscpp::testing;
  auto server = testing::ScriptedServer::create();
  if (!server) {
    std::cerr << harnesscpp::describe(server.error()) << '\n';
    return 1;
  }

  // Match responses by request content so two conversations can overlap in any order.
  auto enqueue = [&](std::string match, std::string stream) {
    testing::ScriptedResponse response;
    response.match = std::move(match);
    response.body_chunks.push_back(std::move(stream));
    server->enqueue(std::move(response));
  };

  enqueue("Plan trip and buy lantern",
          testing::anthropic_tool_stream({
              {.id = "call-route",
               .name = "plan_route",
               .arguments = R"({"destination":"harbor"})"},
              {.id = "call-buy",
               .name = "buy_item",
               .arguments = R"({"item":"lantern","gold":15})"},
          }));
  enqueue(R"("tool_use_id":"call-route")",
          testing::anthropic_text_stream("Route takes 12 minutes; lantern purchased."));
  enqueue("Quick status check", testing::anthropic_text_stream("All systems nominal."));

  std::vector<std::jthread> workers;
  std::vector<PendingApproval> approvals;

  harnesscpp::ToolRegistry tools;
  // 1. Off-thread work: move the ToolReply to a background thread.
  const auto route_added = tools.add_deferred<RouteArgs>(
      {.name = "plan_route", .description = "Compute a travel route off the main loop"},
      [&workers](RouteArgs args, harnesscpp::ToolReply<RouteResult> reply) {
        workers.emplace_back(
            [args = std::move(args), reply = std::move(reply)]() mutable {
              if (reply.cancelled()) {
                return;
              }
              const std::int32_t minutes = args.destination == "harbor" ? 12 : 30;
              static_cast<void>(reply.complete(RouteResult{
                  .reachable = true,
                  .minutes = minutes,
              }));
            });
      });
  if (!route_added) {
    std::cerr << harnesscpp::describe(route_added.error()) << '\n';
    return 1;
  }

  // 2. Host-loop approval: stash the ToolReply until the user decides.
  const auto buy_added = tools.add_deferred<PurchaseArgs>(
      {.name = "buy_item", .description = "Ask the user to approve a purchase"},
      [&approvals](PurchaseArgs args, harnesscpp::ToolReply<PurchaseResult> reply) {
        approvals.push_back(PendingApproval{
            .args = std::move(args),
            .reply = std::move(reply),
        });
      });
  if (!buy_added) {
    std::cerr << harnesscpp::describe(buy_added.error()) << '\n';
    return 1;
  }

  auto harness = harnesscpp::Harness::create(
      {
          .base_url = server->url(),
          .api_key = "test-key",
          .model = "test-model",
      },
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  auto traveler = harnesscpp::Conversation::create();
  auto status_check = harnesscpp::Conversation::create();

  std::optional<harnesscpp::Result<harnesscpp::Completion>> traveler_done;
  auto traveler_turn = harness->send(
      traveler, "Plan trip and buy lantern",
      {.on_finished = [&](auto result) { traveler_done = std::move(result); }});
  if (!traveler_turn) {
    std::cerr << harnesscpp::describe(traveler_turn.error()) << '\n';
    return 1;
  }

  // Pump until the purchase approval is waiting on the user.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (approvals.empty() && std::chrono::steady_clock::now() < deadline) {
    static_cast<void>(harness->update());
    std::this_thread::yield();
  }
  if (approvals.empty()) {
    std::cerr << "Timed out waiting for deferred approval\n";
    return 1;
  }

  // Meanwhile, a second conversation completes its turn without being blocked.
  std::optional<harnesscpp::Result<harnesscpp::Completion>> status_done;
  auto status_turn = harness->send(
      status_check, "Quick status check",
      {.on_finished = [&](auto result) { status_done = std::move(result); }});
  if (!status_turn) {
    std::cerr << harnesscpp::describe(status_turn.error()) << '\n';
    return 1;
  }
  while (!status_done && std::chrono::steady_clock::now() < deadline) {
    static_cast<void>(harness->update());
    std::this_thread::yield();
  }
  if (!status_done || !*status_done || traveler_done.has_value()) {
    std::cerr << "Second conversation did not complete while approval was pending\n";
    return 1;
  }

  // Now the user clicks Approve.
  for (auto& pending : approvals) {
    if (pending.args.gold <= 20) {
      static_cast<void>(pending.reply.complete(PurchaseResult{
          .approved = true,
          .receipt = "bought-" + pending.args.item,
      }));
    } else {
      static_cast<void>(pending.reply.fail("budget exceeded"));
    }
  }
  approvals.clear();

  while (!traveler_done && std::chrono::steady_clock::now() < deadline) {
    static_cast<void>(harness->update());
    std::this_thread::yield();
  }
  if (!traveler_done || !*traveler_done) {
    std::cerr << (traveler_done ? harnesscpp::describe(traveler_done->error())
                                : "Timed out waiting for traveler turn")
              << '\n';
    return 1;
  }

  const auto requests = server->requests();
  if (requests.size() != 3 || (*traveler_done)->tool_call_count != 2 ||
      (*status_done)->text != "All systems nominal.") {
    std::cerr << "Unexpected scripted exchange\n";
    return 1;
  }
  std::cout << (*status_done)->text << '\n' << (*traveler_done)->text << '\n';
  return 0;
}
