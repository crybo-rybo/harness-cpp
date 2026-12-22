// A toolbox: an object whose annotated member functions are tools. Shows described
// and constrained arguments, and a tool that refuses a call.

#include <cstdint>
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

struct WaterArguments {
  [[
    = schemacpp::description{"Bed number"}, = schemacpp::range{.min = 1, .max = 3}
  ]] std::int32_t bed;
  [[= schemacpp::description{"Liters to pour"}]] double liters{1.0};
};

class Greenhouse {
public:
  [[= schemacpp::tool{"Read the temperature in Celsius"}]] double temperature() const {
    return vents_open_ ? 21.0 : 27.0;
  }

  [[= schemacpp::tool{"Open or close the roof vents"}]] void
      set_vents(const bool open) {
    vents_open_ = open;
  }

  [[= schemacpp::tool{"Water one bed"}]] schemacpp::Status
      water(const WaterArguments arguments) {
    if (arguments.liters > tank_) {
      // The model reads this text and can call again.
      return schemacpp::fail("only 5 liters are left");
    }
    tank_ -= arguments.liters;
    return {};
  }

  double tank() const { return tank_; } // not annotated, so not a tool

private:
  bool vents_open_{false};
  double tank_{5.0};
};

int main(const int argc, char* argv[]) {
  // The registry shares ownership. add(Greenhouse{}) would take it instead.
  const auto house = std::make_shared<Greenhouse>();
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add(house);
  if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }

  // Prints the generated schemas. Needs no model.
  if (argc == 2 && std::string_view{argv[1]} == "--schemas") {
    const auto manifest = tools.to_json();
    if (!manifest) {
      std::cerr << harnesscpp::describe(manifest.error()) << '\n';
      return 1;
    }
    std::cout << manifest->text << '\n';
    return 0;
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

  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    std::cerr << harnesscpp::describe(conversation.error()) << '\n';
    return 1;
  }

  const std::string question = "Open the vents, then pour 2 liters of water on bed 3.";
  const auto reply = harness->send_and_wait(*conversation, question);
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
  std::cout << "left in the tank: " << house->tank() << '\n';
}
