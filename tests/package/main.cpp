#include <harness/harness.hpp>
#include <string>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  harness::ToolRegistry registry;
  if (!registry.add<^^order_status>()) {
    return 1;
  }
  auto manifest = registry.to_json();
  if (!manifest || !schemacpp::JsonView::parse(*manifest)) {
    return 2;
  }

  auto agent = harness::Agent::create({
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harness::ProviderDialect::openai_compatible,
  });
  if (!agent || !agent->tools().add<^^order_status>() ||
      !agent->tools().contains("order_status")) {
    return 3;
  }
  return 0;
}
