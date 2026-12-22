// Tests an application without a model. harnesscpp::testing is a scripted HTTP server
// on 127.0.0.1, so the whole of harnesscpp runs: only the replies are canned.

#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <string>
#include <utility>

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  if (order_id == 1042) {
    return "Out for delivery. Expected by 6 PM.";
  }
  return "Order not found.";
}

int main() {
  auto server = harnesscpp::testing::ScriptedServer::create();
  if (!server) {
    std::cerr << harnesscpp::describe(server.error()) << '\n';
    return 1;
  }

  // First the model asks for the delivery status.
  const std::string arguments = R"({"order_id":1042})";
  const harnesscpp::testing::ToolUseBlock call{
      .id = "call-1",
      .name = "order_status",
      .arguments = arguments,
  };
  const auto tool_stream = harnesscpp::testing::anthropic_tool_stream({call});
  harnesscpp::testing::ScriptedResponse first_reply;
  first_reply.body_chunks.push_back(tool_stream);
  server->enqueue(std::move(first_reply));

  // After receiving the tool result, the model answers the question.
  const std::string expected =
      "Order 1042 is out for delivery and should arrive by 6 PM.";
  const auto text_stream = harnesscpp::testing::anthropic_text_stream(expected);
  harnesscpp::testing::ScriptedResponse final_reply;
  final_reply.body_chunks.push_back(text_stream);
  server->enqueue(std::move(final_reply));

  harnesscpp::ToolRegistry tools;
  const auto added = tools.add<^^order_status>();
  if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  harnesscpp::Config config{
      .base_url = server->url(),
      .api_key = "test-key",
      .model = "test-model",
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

  const auto requests = server->requests();
  const bool called_once = reply->tool_call_count == 1;
  const bool sent_result =
      requests.size() == 2 &&
      requests[1].body.contains("Out for delivery. Expected by 6 PM.");
  if (!called_once || !sent_result || reply->text != expected) {
    std::cerr << "failed\n";
    return 1;
  }
  std::cout << "passed\n";
}
