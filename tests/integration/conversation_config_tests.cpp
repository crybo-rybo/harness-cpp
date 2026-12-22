#include "support/harness_test_support.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <harnesscpp/harnesscpp.hpp>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace harnesscpp::test_support;
using harnesscpp::Conversation;
using harnesscpp::ErrorCategory;
using harnesscpp::ProviderDialect;
using harnesscpp::SamplingConfig;
using harnesscpp::ToolRegistry;

namespace {

// A character of a game. Every merchant has a tool of the same name, which has to
// act for its own owner.
class Merchant {
public:
  [[= schemacpp::tool{"Sell an item to the player"}]] std::string
      trade(std::string item) {
    sold_.push_back(std::move(item));
    return "sold";
  }

  const std::vector<std::string>& sold() const { return sold_; }

private:
  std::vector<std::string> sold_{};
};

[[= schemacpp::tool{"Describe the surroundings"}]] std::string look() { return "dusk"; }

[[nodiscard]] ToolRegistry tools_of(const std::shared_ptr<Merchant>& merchant) {
  ToolRegistry tools;
  REQUIRE(tools.add(merchant));
  return tools;
}

[[nodiscard]] harnesscpp::Config config_for(const ProviderDialect dialect) {
  auto config = test_config();
  config.dialect = dialect;
  config.model = "harness-model";
  config.sampling = {.temperature = 0.5, .max_tokens = 100};
  return config;
}

[[nodiscard]] ScriptedResponse text_reply(const ProviderDialect dialect,
                                          const std::string_view text) {
  return scripted_response(dialect == ProviderDialect::anthropic
                               ? anthropic_text_stream(text)
                               : openai_text_stream(text));
}

// One call to `name`, whose id is unique within a conversation.
[[nodiscard]] ScriptedResponse tool_reply(const ProviderDialect dialect,
                                          const std::string_view name,
                                          const std::string_view arguments,
                                          const std::string_view id = "call-1") {
  return scripted_response(
      dialect == ProviderDialect::anthropic
          ? anthropic_tool_stream({{.id = id, .name = name, .arguments = arguments}})
          : openai_tool_stream({{.id = id, .name = name, .arguments = arguments}}));
}

[[nodiscard]] std::string member(const schemacpp::JsonView& owner,
                                 const std::string_view name) {
  const auto value = owner.find(name);
  return value ? value->to_json().text : std::string{};
}

// What a request says about the settings a Conversation can replace. A member the
// request omits is empty.
struct SentSettings {
  std::string model{};
  std::string temperature{};
  std::string max_tokens{};
  std::vector<std::string> tools{};

  bool operator==(const SentSettings&) const = default;
};

[[nodiscard]] SentSettings settings_in(const harnesscpp::testing::CapturedRequest& sent,
                                       const ProviderDialect dialect) {
  const auto body = unwrap(schemacpp::JsonView::parse(sent.body).transform_error(
      [](const schemacpp::Error& error) {
        return harnesscpp::Error{.message = error.message};
      }));
  SentSettings settings{
      .model = member(body, "model"),
      .temperature = member(body, "temperature"),
      .max_tokens = member(body, "max_tokens"),
  };
  if (const auto tools = body.find("tools")) {
    for (std::size_t index = 0; index < tools->size(); ++index) {
      const auto tool = *tools->at(index);
      settings.tools.push_back(
          member(dialect == ProviderDialect::anthropic ? tool : *tool.find("function"),
                 "name"));
    }
  }
  return settings;
}

[[nodiscard]] bool contains(const std::string_view text, const std::string_view part) {
  return text.find(part) != std::string_view::npos;
}

} // namespace

TEST_CASE("each Conversation sends its own model, sampling and tools") {
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  const auto anna = std::make_shared<Merchant>();
  const auto bram = std::make_shared<Merchant>();
  auto fixture = make_harness_fixture(
      config_for(dialect), {tool_reply(dialect, "trade", R"({"item":"rope"})"),
                            text_reply(dialect, "Here is your rope."),
                            tool_reply(dialect, "trade", R"({"item":"lamp"})"),
                            text_reply(dialect, "Here is your lamp."),
                            text_reply(dialect, "Hm."), text_reply(dialect, "Dusk.")});
  auto& harness = fixture.harness;
  REQUIRE(harness.tools().add<^^look>());

  auto annas = Conversation::create({
      .model = "anna-model",
      .sampling = SamplingConfig{.temperature = 0.25, .max_tokens = 7},
      .tools = tools_of(anna),
  });
  auto brams = Conversation::create({.tools = tools_of(bram)});
  auto mute = Conversation::create({.tools = ToolRegistry{}});
  REQUIRE(harness.send_and_wait(annas, "Rope, please."));
  REQUIRE(harness.send_and_wait(brams, "A lamp, please."));
  REQUIRE(harness.send_and_wait(mute, "Hello?"));
  REQUIRE(harness.send_and_wait(fixture.conversation, "What time is it?"));

  const auto sent = fixture.server.requests();
  REQUIRE(sent.size() == 6);
  const SentSettings annas_settings{R"("anna-model")", "0.25", "7", {R"("trade")"}};
  const SentSettings brams_settings{R"("harness-model")", "0.5", "100", {R"("trade")"}};
  CHECK(settings_in(sent[0], dialect) == annas_settings);
  CHECK(settings_in(sent[1], dialect) == annas_settings);
  CHECK(settings_in(sent[2], dialect) == brams_settings);
  CHECK(settings_in(sent[4], dialect) ==
        SentSettings{R"("harness-model")", "0.5", "100", {}});
  CHECK(settings_in(sent[5], dialect) ==
        SentSettings{R"("harness-model")", "0.5", "100", {R"("look")"}});
  CHECK(anna->sold() == std::vector<std::string>{"rope"});
  CHECK(bram->sold() == std::vector<std::string>{"lamp"});
}

TEST_CASE("a Conversation cannot call a tool of the Harness that it does not offer") {
  constexpr auto dialect = ProviderDialect::anthropic;
  auto fixture =
      make_harness_fixture(config_for(dialect), {tool_reply(dialect, "look", "{}"),
                                                 text_reply(dialect, "Never mind.")});
  bool looked = false;
  REQUIRE(fixture.harness.tools().add_dynamic(
      {.name = "look", .input_schema = {.text = "{}"}},
      [&looked](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
        looked = true;
        return input;
      }));
  auto conversation =
      Conversation::create({.tools = tools_of(std::make_shared<Merchant>())});

  std::vector<harnesscpp::ToolCall> calls;
  const auto turn = unwrap(
      fixture.harness.send(conversation, "Look around.",
                           {.on_tool_call = [&calls](const harnesscpp::ToolCall& call) {
                             calls.push_back(call);
                           }}));
  REQUIRE(pump_until(fixture.harness, [&turn] { return turn.finished(); }));

  CHECK_FALSE(looked);
  REQUIRE(calls.size() == 1);
  CHECK(calls.front().is_error);
  // The refusal lists what the model may call instead.
  CHECK(contains(calls.front().result.text, "trade"));
}

TEST_CASE("a changed ConversationConfig applies to the next turn only") {
  constexpr auto dialect = ProviderDialect::anthropic;
  const auto before = std::make_shared<Merchant>();
  auto opening = tool_reply(dialect, "trade", R"({"item":"rope"})");
  opening.hold = true;
  auto fixture = make_harness_fixture(
      config_for(dialect),
      {std::move(opening), text_reply(dialect, "Sold."), text_reply(dialect, "Bye.")});
  auto& [server, harness, unused] = fixture;
  auto conversation = Conversation::create({
      .system_prompt = "You are awake.",
      .model = "first-model",
      .tools = tools_of(before),
  });

  const auto turn = unwrap(harness.send(conversation, "Rope, please."));
  REQUIRE(server.wait_for_request(1));
  auto& config = conversation.config();
  config.system_prompt = "You are asleep.";
  config.model = "second-model";
  config.sampling = SamplingConfig{.max_tokens = 9};
  config.tools = ToolRegistry{};
  REQUIRE(config.tools->add<^^look>());
  server.release();
  REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));
  REQUIRE(harness.send_and_wait(conversation, "Goodbye."));

  const auto sent = server.requests();
  REQUIRE(sent.size() == 3);
  // The running turn's second request, made after the change.
  CHECK(settings_in(sent[1], dialect) ==
        SentSettings{R"("first-model")", "0.5", "100", {R"("trade")"}});
  CHECK(contains(sent[1].body, "You are awake."));
  CHECK(before->sold() == std::vector<std::string>{"rope"});
  CHECK(settings_in(sent[2], dialect) ==
        SentSettings{R"("second-model")", "", "9", {R"("look")"}});
  CHECK(contains(sent[2].body, "You are asleep."));
}

TEST_CASE("send() refuses a ConversationConfig that its Harness cannot use") {
  constexpr auto dialect = ProviderDialect::anthropic;
  auto fixture =
      make_harness_fixture(config_for(dialect), {text_reply(dialect, "Hi.")});
  auto& conversation = fixture.conversation;
  const auto refusal = [&] {
    const auto turn = fixture.harness.send(conversation, "Hello.");
    REQUIRE_FALSE(turn);
    CHECK(turn.error().category == ErrorCategory::invalid_argument);
    CHECK_FALSE(conversation.busy());
    return turn.error().message;
  };

  conversation.config().model = "";
  CHECK(contains(refusal(), "model must not be empty"));
  conversation.config().model.reset();

  // Valid for the OpenAI-compatible dialect alone.
  conversation.config().sampling = SamplingConfig{.temperature = 1.5};
  CHECK(contains(refusal(), "Anthropic temperature must be"));
  conversation.config().sampling = SamplingConfig{.seed = 1};
  CHECK(contains(refusal(), "seed requires"));

  conversation.config().sampling.reset();
  CHECK(fixture.harness.send_and_wait(conversation, "Hello."));
}
