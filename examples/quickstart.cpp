#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>
#include <utility>

// Replace this sample order with a lookup in your database.
[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  if (order_id == 1042) {
    return "Out for delivery. Expected by 6 PM.";
  }
  return "Order not found.";
}

int main() {
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add<^^order_status>();
  if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  // A local Ollama server: `ollama pull qwen2.5:7b`.
  harnesscpp::Config config{
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  };
  auto harness = harnesscpp::Harness::create(config, std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  harnesscpp::ConversationConfig instructions;
  instructions.system_prompt = "Use order_status to look up orders.";
  auto conversation = harnesscpp::Conversation::create(instructions);
  if (!conversation) {
    std::cerr << harnesscpp::describe(conversation.error()) << '\n';
    return 1;
  }

  const std::string question = "Where is order 1042?";
  const auto reply = harness->send_and_wait(*conversation, question);
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
}
