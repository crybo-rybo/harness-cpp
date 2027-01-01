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
#include <variant>
#include <vector>

using namespace harnesscpp::test_support;
using harnesscpp::Conversation;
using harnesscpp::ErrorCategory;
using harnesscpp::ProviderDialect;
using harnesscpp::SamplingOverrides;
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
  std::string top_p{};
  std::string max_tokens{};
  std::string seed{};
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
      .top_p = member(body, "top_p"),
      .max_tokens = member(body, "max_tokens"),
      .seed = member(body, "seed"),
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

[[nodiscard]] std::vector<std::string> user_texts(const Conversation& conversation) {
  std::vector<std::string> texts;
  for (const auto& message : conversation.messages()) {
    const auto* text = std::get_if<harnesscpp::TextBlock>(&message.content.front());
    if (message.role == harnesscpp::Role::user && text != nullptr) {
      texts.push_back(text->text);
    }
  }
  return texts;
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
      .sampling = SamplingOverrides{.temperature = 0.25, .max_tokens = 7},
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
  const SentSettings annas_settings{
      .model = R"("anna-model")",
      .temperature = "0.25",
      .max_tokens = "7",
      .tools = {R"("trade")"},
  };
  const SentSettings brams_settings{
      .model = R"("harness-model")",
      .temperature = "0.5",
      .max_tokens = "100",
      .tools = {R"("trade")"},
  };
  CHECK(settings_in(sent[0], dialect) == annas_settings);
  CHECK(settings_in(sent[1], dialect) == annas_settings);
  CHECK(settings_in(sent[2], dialect) == brams_settings);
  CHECK(settings_in(sent[4], dialect) == SentSettings{
                                             .model = R"("harness-model")",
                                             .temperature = "0.5",
                                             .max_tokens = "100",
                                         });
  CHECK(settings_in(sent[5], dialect) == SentSettings{
                                             .model = R"("harness-model")",
                                             .temperature = "0.5",
                                             .max_tokens = "100",
                                             .tools = {R"("look")"},
                                         });
  CHECK(anna->sold() == std::vector<std::string>{"rope"});
  CHECK(bram->sold() == std::vector<std::string>{"lamp"});
}

TEST_CASE("a partial Harness sampling initializer keeps the default token limit") {
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  auto config = config_for(dialect);
  config.sampling = {.temperature = 0.5};
  auto fixture = make_harness_fixture(config, {text_reply(dialect, "Hello.")});
  REQUIRE(fixture.harness.send_and_wait(fixture.conversation, "Hello."));
  const auto sent = fixture.server.requests();
  REQUIRE(sent.size() == 1);
  const auto settings = settings_in(sent[0], dialect);
  CHECK(settings.temperature == "0.5");
  CHECK(settings.max_tokens == "1024");
}

TEST_CASE("ConversationConfig::sampling inherits unset fields from Config::sampling") {
  SECTION("Anthropic inherits max_tokens when only temperature is overridden") {
    constexpr auto dialect = ProviderDialect::anthropic;
    auto fixture =
        make_harness_fixture(config_for(dialect), {text_reply(dialect, "Warm.")});
    auto conversation = Conversation::create({
        .sampling = SamplingOverrides{.temperature = 0.8},
    });
    REQUIRE(fixture.harness.send_and_wait(conversation, "Hello."));
    const auto sent = fixture.server.requests();
    REQUIRE(sent.size() == 1);
    CHECK(settings_in(sent[0], dialect) == SentSettings{
                                               .model = R"("harness-model")",
                                               .temperature = "0.8",
                                               .max_tokens = "100",
                                           });
  }

  SECTION("OpenAI-compatible preserves max_tokens, top_p and seed") {
    constexpr auto dialect = ProviderDialect::openai_compatible;
    auto config = config_for(dialect);
    config.sampling.top_p = 0.9;
    config.sampling.seed = 42;
    auto fixture =
        make_harness_fixture(std::move(config), {text_reply(dialect, "Seeded.")});
    auto conversation = Conversation::create({
        .sampling = SamplingOverrides{.temperature = 0.8},
    });
    REQUIRE(fixture.harness.send_and_wait(conversation, "Hello."));
    const auto sent = fixture.server.requests();
    REQUIRE(sent.size() == 1);
    CHECK(settings_in(sent[0], dialect) == SentSettings{
                                               .model = R"("harness-model")",
                                               .temperature = "0.8",
                                               .top_p = "0.9",
                                               .max_tokens = "100",
                                               .seed = "42",
                                           });
  }

  SECTION("OpenAI-compatible keeps an unset Harness max_tokens omitted") {
    constexpr auto dialect = ProviderDialect::openai_compatible;
    auto config = config_for(dialect);
    config.sampling.max_tokens.reset();
    config.sampling.top_p = 0.9;
    config.sampling.seed = 7;
    auto fixture = make_harness_fixture(std::move(config),
                                        {text_reply(dialect, "Default limit.")});
    auto conversation = Conversation::create({
        .sampling = SamplingOverrides{.temperature = 0.8},
    });
    REQUIRE(fixture.harness.send_and_wait(conversation, "Hello."));
    const auto sent = fixture.server.requests();
    REQUIRE(sent.size() == 1);
    CHECK(settings_in(sent[0], dialect) == SentSettings{
                                               .model = R"("harness-model")",
                                               .temperature = "0.8",
                                               .top_p = "0.9",
                                               .seed = "7",
                                           });
  }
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
  CHECK(conversation.turn_count() == 1);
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
  config.sampling = {.max_tokens = 9};
  config.tools = ToolRegistry{};
  REQUIRE(config.tools->add<^^look>());
  server.release();
  REQUIRE(pump_until(harness, [&turn] { return turn.finished(); }));
  REQUIRE(harness.send_and_wait(conversation, "Goodbye."));

  const auto sent = server.requests();
  REQUIRE(sent.size() == 3);
  // The running turn's second request, made after the change.
  CHECK(settings_in(sent[1], dialect) == SentSettings{
                                             .model = R"("first-model")",
                                             .temperature = "0.5",
                                             .max_tokens = "100",
                                             .tools = {R"("trade")"},
                                         });
  CHECK(contains(sent[1].body, "You are awake."));
  CHECK(before->sold() == std::vector<std::string>{"rope"});
  CHECK(settings_in(sent[2], dialect) == SentSettings{
                                             .model = R"("second-model")",
                                             .temperature = "0.5",
                                             .max_tokens = "9",
                                             .tools = {R"("look")"},
                                         });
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
  conversation.config().sampling = SamplingOverrides{.temperature = 1.5};
  CHECK(contains(refusal(), "Anthropic temperature must be"));
  conversation.config().sampling = SamplingOverrides{.top_p = 0.0};
  CHECK(contains(refusal(), "top_p must be"));
  conversation.config().sampling = SamplingOverrides{.max_tokens = 0};
  CHECK(contains(refusal(), "Anthropic max_tokens must be"));
  conversation.config().sampling = SamplingOverrides{.seed = 1};
  CHECK(contains(refusal(), "seed requires"));

  conversation.config().sampling.reset();
  CHECK(fixture.harness.send_and_wait(conversation, "Hello."));
}

TEST_CASE("send() refuses a moved-from ToolRegistry in ConversationConfig::tools") {
  constexpr auto dialect = ProviderDialect::anthropic;
  auto fixture = make_harness_fixture(config_for(dialect), {});
  auto conversation = Conversation::create({.tools = ToolRegistry{}});
  auto moved = std::move(*conversation.config().tools);
  static_cast<void>(moved);

  const auto turn = fixture.harness.send(conversation, "Hello.");
  REQUIRE_FALSE(turn);
  CHECK(turn.error().category == ErrorCategory::invalid_state);
  CHECK_FALSE(conversation.busy());

  // The rejected send() must not revive the moved-from registry.
  const auto added = conversation.config().tools->add<^^look>();
  REQUIRE_FALSE(added);
  CHECK(added.error().category == ErrorCategory::invalid_state);
}

TEST_CASE("structured turns check response-format collisions against "
          "ConversationConfig::tools") {
  struct Note {
    std::string text{};
  };
  constexpr auto dialect = ProviderDialect::anthropic;
  auto fixture = make_harness_fixture(
      config_for(dialect),
      {tool_reply(dialect, "look", R"({"text":"dusk"})", "answer-look"),
       tool_reply(dialect, "respond", R"({"text":"done"})", "answer-respond")});
  auto& harness = fixture.harness;
  REQUIRE(harness.tools().add<^^look>());
  REQUIRE(harness.tools().add_dynamic(
      {.name = "respond", .input_schema = {.text = R"({"type":"object"})"}},
      [](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
        return input;
      }));

  auto conversation =
      Conversation::create({.tools = tools_of(std::make_shared<Merchant>())});

  // Collides with ConversationConfig::tools ("trade").
  const auto collided =
      harness.send_structured(conversation, "Trade.",
                              harnesscpp::ResponseFormat{
                                  .name = "trade",
                                  .schema = {.text = R"({"type":"object"})"},
                              });
  REQUIRE_FALSE(collided);
  CHECK(collided.error().category == ErrorCategory::invalid_argument);
  CHECK_FALSE(conversation.busy());

  // Allowed: "look" exists only in shadowed harness.tools().
  const auto looked = unwrap(
      harness.send_and_wait_structured(conversation, "Look.",
                                       harnesscpp::ResponseFormat{
                                           .name = "look",
                                           .schema = {.text = R"({"type":"object"})"},
                                       }));
  REQUIRE(looked.structured);
  CHECK(looked.structured->text == R"({"text":"dusk"})");

  // Allowed: ask<T>() uses "respond", which exists only in shadowed harness.tools().
  const auto asked = unwrap(harness.ask<Note>(conversation, "Report."));
  CHECK(asked.value.text == "done");

  // Collides once "respond" is registered in ConversationConfig::tools.
  REQUIRE(conversation.config().tools->add_dynamic(
      {.name = "respond", .input_schema = {.text = R"({"type":"object"})"}},
      [](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
        return input;
      }));
  const auto blocked = harness.ask<Note>(conversation, "Report again.");
  REQUIRE_FALSE(blocked);
  CHECK(blocked.error().category == ErrorCategory::invalid_argument);
  CHECK_FALSE(conversation.busy());
}

TEST_CASE("a trimmed Conversation sends whole turns after a tool round") {
  const auto dialect =
      GENERATE(ProviderDialect::anthropic, ProviderDialect::openai_compatible);
  auto fixture = make_harness_fixture(
      config_for(dialect),
      {text_reply(dialect, "Welcome."),
       tool_reply(dialect, "trade", R"({"item":"rope"})", "call-rope"),
       text_reply(dialect, "Sold."), text_reply(dialect, "Bye.")});
  auto& harness = fixture.harness;
  auto conversation = Conversation::create({
      .system_prompt = "You are Anna.",
      .tools = tools_of(std::make_shared<Merchant>()),
  });
  REQUIRE(harness.send_and_wait(conversation, "Hello."));
  REQUIRE(harness.send_and_wait(conversation, "Rope, please."));
  REQUIRE(conversation.turn_count() == 2);
  REQUIRE(conversation.message_count() == 6);

  conversation.keep_last_turns(2);
  CHECK(conversation.message_count() == 6);
  conversation.keep_last_turns(1);
  CHECK(user_texts(conversation) == std::vector<std::string>{"Rope, please."});

  REQUIRE(harness.send_and_wait(conversation, "Goodbye."));
  CHECK(conversation.turn_count() == 2);
  // Restoring counts from scratch what trimming and the commit counted in steps.
  const auto saved = unwrap(conversation.to_json());
  CHECK(conversation.payload_bytes() ==
        unwrap(Conversation::from_json(saved)).payload_bytes());
  const auto body = fixture.server.requests().back().body;
  CHECK(contains(body, "You are Anna."));
  CHECK_FALSE(contains(body, "Hello."));
  // The oldest message the request carries is the user's, and the call still
  // precedes its result.
  const auto asked = body.find("Rope, please.");
  const auto called = body.find("call-rope");
  const auto answered = body.find("call-rope", called + 1);
  CHECK(asked < called);
  CHECK(called < answered);
  CHECK(answered != std::string::npos);

  conversation.keep_last_turns(0);
  CHECK(conversation.empty());
  CHECK(conversation.payload_bytes() == std::string_view{"You are Anna."}.size());
}

TEST_CASE("trimming while a turn runs leaves that turn's history alone") {
  constexpr auto dialect = ProviderDialect::anthropic;
  auto fixture =
      make_harness_fixture(config_for(dialect), {text_reply(dialect, "Welcome."),
                                                 tool_reply(dialect, "forget", "{}"),
                                                 text_reply(dialect, "Who are you?")});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;
  // The turn's second request is written only after this handler has returned.
  REQUIRE(harness.tools().add_dynamic(
      {.name = "forget", .input_schema = {.text = "{}"}},
      [&conversation](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
        conversation.keep_last_turns(0);
        return input;
      }));
  REQUIRE(harness.send_and_wait(conversation, "Hello."));
  REQUIRE(harness.send_and_wait(conversation, "Forget me."));

  CHECK(contains(fixture.server.requests().back().body, "Hello."));
  CHECK(user_texts(conversation) == std::vector<std::string>{"Forget me."});
  CHECK(conversation.message_count() == 4);
}

TEST_CASE("trimming makes room under the Conversation byte limit") {
  constexpr auto dialect = ProviderDialect::anthropic;
  auto config = config_for(dialect);
  config.limits.max_conversation_bytes = 64;
  const std::string reply(20, 'r');
  auto fixture = make_harness_fixture(std::move(config), {text_reply(dialect, reply),
                                                          text_reply(dialect, reply),
                                                          text_reply(dialect, reply)});
  auto& harness = fixture.harness;
  auto& conversation = fixture.conversation;
  const std::string question(10, 'q');
  REQUIRE(harness.send_and_wait(conversation, question));
  REQUIRE(harness.send_and_wait(conversation, question));
  CHECK(conversation.payload_bytes() == 60);

  const auto full = harness.send(conversation, question);
  REQUIRE_FALSE(full);
  CHECK(full.error().category == ErrorCategory::resource_limit);

  // The recipe the guide gives for a byte budget.
  while (conversation.payload_bytes() > 32 && conversation.turn_count() > 1) {
    conversation.keep_last_turns(conversation.turn_count() / 2);
  }
  CHECK(conversation.payload_bytes() == 30);
  // A prompt that grows between turns counts too.
  conversation.config().system_prompt = std::string(30, 'p');
  CHECK_FALSE(harness.send(conversation, question));
  conversation.config().system_prompt.clear();
  CHECK(harness.send_and_wait(conversation, question));
}
