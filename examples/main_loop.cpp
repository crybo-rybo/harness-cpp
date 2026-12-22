// Stream an answer while the game keeps running.

#include <chrono>
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

class Game {
public:
  [[= schemacpp::tool{"Read the player's score"}]] int score() const { return score_; }

  void tick() { ++score_; }

private:
  int score_{0};
};

int main() {
  // Declared before the harness, because the registered tool uses it.
  const auto game = std::make_shared<Game>();
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add(game);
  if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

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

  harnesscpp::ConversationConfig settings;
  settings.system_prompt = "Be brief.";
  auto conversation = harnesscpp::Conversation::create(settings);
  if (!conversation) {
    std::cerr << harnesscpp::describe(conversation.error()) << '\n';
    return 1;
  }

  int exit_code = 0;
  harnesscpp::TurnCallbacks callbacks;
  callbacks.on_text_delta = [](std::string_view text) {
    std::cout << text << std::flush;
  };
  callbacks.on_tool_call = [](const harnesscpp::ToolCall& call) {
    std::cout << '[' << call.name << " -> " << call.result.text << "]\n";
  };
  callbacks.on_finished =
      [&exit_code](const harnesscpp::Result<harnesscpp::Completion>& result) {
        if (!result) {
          std::cerr << harnesscpp::describe(result.error()) << '\n';
          exit_code = 1;
          return;
        }
        std::cout << '\n';
      };

  const std::string question = "How is the player doing?";
  auto turn = harness->send(*conversation, question, std::move(callbacks));
  if (!turn) {
    std::cerr << harnesscpp::describe(turn.error()) << '\n';
    return 1;
  }

  harnesscpp::UpdateOptions options;
  options.time_budget = std::chrono::milliseconds{2};
  while (!turn->finished()) {
    game->tick();
    harness->update(options);
    std::this_thread::sleep_for(std::chrono::milliseconds{16}); // the rest of the frame
  }
  return exit_code;
}
