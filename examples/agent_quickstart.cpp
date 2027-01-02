#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  auto agent = harnesscpp::Agent::create({
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  });
  if (!agent) {
    std::cerr << harnesscpp::describe(agent.error()) << '\n';
    return 1;
  }
  if (auto added = agent->tools().add<^^order_status>(); !added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  auto reply = agent->run("Where is order 1042?");
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
}
