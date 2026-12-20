#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>
#include <utility>

// Replace this fixed reading with a call to your weather service.
[[= schemacpp::tool{"Get the weather"}]] std::string weather(std::string city) {
  return city + ": 18C and sunny";
}

int main() {
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add<^^weather>();
  if (!added) {
    std::cerr << added.error().message << '\n';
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
    std::cerr << harness.error().message << '\n';
    return 1;
  }

  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    std::cerr << conversation.error().message << '\n';
    return 1;
  }

  const std::string question = "Do I need an umbrella in Oslo today?";
  const auto reply = harness->send_and_wait(*conversation, question);
  if (!reply) {
    std::cerr << reply.error().message << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
}
