// ask<T>() makes the model answer with a C++ struct.

#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>

struct Verdict {
  [[= schemacpp::description{"Is the claim true?"}]] bool supported;
  [[= schemacpp::description{"One sentence explaining why"}]] std::string reason;
};

int main() {
  harnesscpp::Config config{
      .base_url = "http://127.0.0.1:11434/v1",
      .model = "qwen2.5:7b",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  };
  auto harness = harnesscpp::Harness::create(config);
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    std::cerr << harnesscpp::describe(conversation.error()) << '\n';
    return 1;
  }

  const std::string question = "Is the moon made of cheese?";
  const auto answer = harness->ask<Verdict>(*conversation, question);
  if (!answer) {
    std::cerr << harnesscpp::describe(answer.error()) << '\n';
    return 1;
  }

  const Verdict& verdict = answer->value;
  std::cout << std::boolalpha << verdict.supported << ": " << verdict.reason << '\n';
}
