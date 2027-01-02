#include <harness/harness.hpp>
#include <string>

#ifdef TESTING_SUPPORT
#include <harness/testing/scripted_server.hpp>
#include <harness/testing/streams.hpp>
#endif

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

#ifdef TESTING_SUPPORT
  auto server = harness::testing::ScriptedServer::create();
  if (!server) {
    return 4;
  }
  server->enqueue({.body_chunks = {harness::testing::openai_tool_stream({
                       {.id = "call_1",
                        .name = "order_status",
                        .arguments = R"({"order_id":1042})"},
                   })}});
  server->enqueue(
      {.body_chunks = {harness::testing::openai_text_stream("Order 1042 is out.")}});
  auto live = harness::Agent::create({
      .base_url = server->url() + "/v1",
      .model = "qwen2.5:7b",
      .dialect = harness::ProviderDialect::openai_compatible,
  });
  if (!live || !live->tools().add<^^order_status>()) {
    return 5;
  }
  auto reply = live->run("Where is order 1042?");
  if (!reply || reply->text != "Order 1042 is out.") {
    return 6;
  }
#endif
  return 0;
}
