#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>
#include <string_view>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  auto agent = harnesscpp::Agent::create({
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
      .system_prompt = "Answer briefly and use order_status for order lookups.",
  });
  if (!agent) {
    std::cerr << harnesscpp::describe(agent.error()) << '\n';
    return 1;
  }
  if (auto added = agent->tools().add<^^order_status>(); !added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  auto stream_turn = [&](const std::string_view prompt) -> bool {
    const auto reply = agent->run(
        prompt, [](const std::string_view delta) { std::cout << delta << std::flush; });
    std::cout << '\n';
    if (!reply) {
      std::cerr << harnesscpp::describe(reply.error()) << '\n';
      return false;
    }
    return true;
  };

  // Initial tool-assisted question, then a follow-up that sees prior history.
  if (!stream_turn("Where is order 1042?")) {
    return 1;
  }
  if (!stream_turn("Should I wait at home for it?")) {
    return 1;
  }

  // Clear history while keeping system_prompt, model, and registered tools.
  agent->reset();
  if (!stream_turn("Check order 9999.")) {
    return 1;
  }
}
