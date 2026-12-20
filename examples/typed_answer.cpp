// ask<T>() makes the model answer with a C++ struct.

#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <string>

struct Verdict {
  [[= schemacpp::description{"Is the claim true?"}]] bool supported{};
  [[= schemacpp::description{"One sentence explaining why"}]] std::string reason{};
};

int main() {
  auto harness = harnesscpp::Harness::create(
      {.base_url = "http://127.0.0.1:11434/v1",
       .model = "qwen2.5:7b",
       .dialect = harnesscpp::ProviderDialect::openai_compatible});
  auto conversation = harnesscpp::Conversation::create();
  if (!harness || !conversation) {
    std::cerr << (harness ? conversation.error() : harness.error()).message << '\n';
    return 1;
  }

  auto answer = harness->ask<Verdict>(*conversation, "Is the moon made of cheese?");
  if (!answer) {
    std::cerr << answer.error().message << '\n';
    return 1;
  }
  std::cout << std::boolalpha << answer->value.supported << ": " << answer->value.reason
            << '\n';
}
