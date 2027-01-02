#include <harnesscpp/harnesscpp.hpp>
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
    return 1;
  }
  if (!agent->tools().add<^^order_status>()) {
    return 2;
  }
  if (!agent->tools().contains("order_status")) {
    return 3;
  }
  return 0;
}
