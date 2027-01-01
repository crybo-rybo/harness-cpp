#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <harnesscpp/harnesscpp.hpp>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

constexpr std::string_view expected_answer = "E2E_SMOKE_OK";

// Only the lookup tool knows this code, so an answer that contains it shows that
// the tool result reached the model.
constexpr std::string_view lookup_code = "KESTREL-7319";

[[nodiscard]] std::string environment(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string{} : std::string{value};
}

[[nodiscard]] int report_error(std::string_view operation,
                               const harnesscpp::Error& error) {
  std::cerr << operation << " failed: " << harnesscpp::describe(error) << '\n';
  return 1;
}

[[nodiscard]] int report_failure(std::string_view step, std::string_view message) {
  std::cerr << step << ": " << message << '\n';
  return 1;
}

// The answer the typed scenario asks for. No member has an initializer, so both are
// required and the server has to hold the model to the whole schema.
struct SmokeAnswer {
  [[= schemacpp::description{"Copy this exactly: E2E_SMOKE_OK"}]] std::string token;
  [[= schemacpp::description{"The sum of 2 and 3"}]] std::int32_t sum;
};

struct LookupArguments {
  [[= schemacpp::description{"The name to look up"}]] std::string name{};
};

struct LookupResult {
  std::string code{};
};

// Reads the server, the model, and the dialect from the environment. Anthropic
// requires an API key. harness-cpp rejects disabled reasoning for Anthropic, so that
// dialect keeps the provider default.
[[nodiscard]] std::expected<harnesscpp::Config, std::string> config_from_environment() {
  auto base_url = environment("HARNESSCPP_E2E_BASE_URL");
  auto model = environment("HARNESSCPP_E2E_MODEL");
  if (base_url.empty() || model.empty()) {
    return std::unexpected("Set HARNESSCPP_E2E_BASE_URL and HARNESSCPP_E2E_MODEL");
  }
  const auto dialect_name = environment("HARNESSCPP_E2E_DIALECT");
  if (!dialect_name.empty() && dialect_name != "openai" &&
      dialect_name != "anthropic") {
    return std::unexpected("HARNESSCPP_E2E_DIALECT must be openai or anthropic, not " +
                           dialect_name);
  }
  const bool anthropic = dialect_name == "anthropic";
  const auto caching = environment("HARNESSCPP_E2E_PROMPT_CACHING");
  if (!caching.empty() && caching != "0" && caching != "1") {
    return std::unexpected("HARNESSCPP_E2E_PROMPT_CACHING must be 0 or 1");
  }
  auto api_key = environment("HARNESSCPP_E2E_API_KEY");
  if (anthropic && api_key.empty()) {
    return std::unexpected(
        "HARNESSCPP_E2E_DIALECT=anthropic requires HARNESSCPP_E2E_API_KEY");
  }
  return harnesscpp::Config{
      .base_url = std::move(base_url),
      .api_key = std::move(api_key),
      .model = std::move(model),
      .dialect = anthropic ? harnesscpp::ProviderDialect::anthropic
                           : harnesscpp::ProviderDialect::openai_compatible,
      .sampling =
          {
              .temperature = anthropic ? std::nullopt : std::optional{0.0},
              .max_tokens = 512,
          },
      .reasoning_mode = anthropic ? harnesscpp::ReasoningMode::provider_default
                                  : harnesscpp::ReasoningMode::disabled,
      .retry =
          {
              .max_attempts = 1,
          },
      .timeouts =
          {
              .connect = std::chrono::seconds{5},
              .transfer = std::chrono::seconds{120},
          },
      .max_tool_rounds = 2,
      .prompt_caching = caching == "1",
  };
}

// A typed turn: the request carries the answer's schema and ask<T>() decodes the reply.
template <schemacpp::SchemaMode Mode>
[[nodiscard]] int run_typed_answer(harnesscpp::Harness& harness,
                                   const std::string_view step) {
  auto conversation = harnesscpp::Conversation::create({
      .system_prompt = "You are a deterministic protocol conformance agent.",
  });
  auto answered = harness.ask<SmokeAnswer, Mode>(
      conversation, "Set token to E2E_SMOKE_OK and sum to the sum of 2 and 3.");
  if (!answered) {
    return report_error(step, answered.error());
  }
  if (answered->value.token != expected_answer || answered->value.sum != 5) {
    return report_failure(step,
                          "unexpected answer " + answered->completion.structured->text);
  }
  std::cout << step << " passed after " << answered->completion.answer_attempt_count
            << " attempt(s).\n";
  return 0;
}

// One tool round, streamed: send() accepts the turn and an update() loop delivers
// the text deltas, the reflected tool call, and the completion.
[[nodiscard]] int run_streamed_tool_turn(harnesscpp::Harness& harness,
                                         harnesscpp::Conversation& conversation) {
  std::string streamed;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  auto turn = harness.send(
      conversation,
      "Call e2e_lookup_code with name \"harnesscpp\" now. After its result, reply with "
      "only the code it returned.",
      {
          .on_text_delta = [&streamed](std::string_view delta) { streamed += delta; },
          .on_finished =
              [&finished](harnesscpp::Result<harnesscpp::Completion> result) {
                finished = std::move(result);
              },
      });
  if (!turn) {
    return report_error("Harness::send", turn.error());
  }
  while (!turn->finished()) {
    if (harness.update().callbacks_delivered == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  if (!finished || !*finished) {
    return finished ? report_error("Streamed tool turn", finished->error())
                    : report_failure("Streamed tool turn", "on_finished never ran");
  }
  const auto& completion = **finished;
  if (completion.tool_call_count != 1) {
    return report_failure("Streamed tool turn",
                          "expected one tool call, observed " +
                              std::to_string(completion.tool_call_count));
  }
  if (streamed.empty()) {
    return report_failure("Streamed tool turn", "on_text_delta received no text");
  }
  if (!completion.text.contains(lookup_code)) {
    return report_failure("Streamed tool turn",
                          "unexpected final text " + completion.text);
  }
  if (completion.usage.cached_input_tokens ||
      completion.usage.cache_write_input_tokens) {
    std::cout << "Tool turn cache usage in tokens: "
              << completion.usage.cached_input_tokens << " read, "
              << completion.usage.cache_write_input_tokens << " written.\n";
  }
  std::cout << "Streamed tool turn passed with " << streamed.size()
            << " streamed byte(s).\n";
  return 0;
}

// Restores the Conversation from its JSON document and sends a follow-up on the
// copy. The server must accept a history that holds a tool call and its result.
[[nodiscard]] int run_restored_follow_up(harnesscpp::Harness& harness,
                                         const harnesscpp::Conversation& conversation) {
  auto saved = conversation.to_json();
  if (!saved) {
    return report_error("Conversation::to_json", saved.error());
  }
  auto restored = harnesscpp::Conversation::from_json(*saved);
  if (!restored) {
    return report_error("Conversation::from_json", restored.error());
  }
  if (restored->message_count() != conversation.message_count()) {
    return report_failure("Restored conversation", "message count changed");
  }
  auto completion = harness.send_and_wait(
      *restored, "Do not call any tool. Repeat the code that e2e_lookup_code returned "
                 "earlier. Reply with only the code.");
  if (!completion) {
    return report_error("Harness::send_and_wait", completion.error());
  }
  if (completion->tool_call_count != 0) {
    return report_failure("Restored follow-up", "the model called a tool again");
  }
  if (!completion->text.contains(lookup_code)) {
    return report_failure("Restored follow-up",
                          "unexpected final text " + completion->text);
  }
  std::cout << "Restored follow-up passed over " << conversation.message_count()
            << " committed message(s).\n";
  return 0;
}

[[nodiscard]] int run_smoke() {
  auto config = config_from_environment();
  if (!config) {
    std::cerr << config.error() << '\n';
    return 2;
  }
  auto created = harnesscpp::Harness::create(std::move(*config));
  if (!created) {
    return report_error("Harness::create", created.error());
  }
  auto harness = std::move(*created);

  // The typed turns run first, while the registry is empty, so their first request asks
  // for the answer in either dialect.
  using enum schemacpp::SchemaMode;
  if (const int status = run_typed_answer<standard>(harness, "Typed answer");
      status != 0) {
    return status;
  }
  if (const int status = run_typed_answer<strict>(harness, "Strict typed answer");
      status != 0) {
    return status;
  }

  auto registration = harness.tools().add<LookupArguments>(
      {
          .name = "e2e_lookup_code",
          .description = "Return the secret code for a name. The code cannot be "
                         "known without calling this tool.",
      },
      [](LookupArguments arguments) -> schemacpp::Result<LookupResult> {
        if (arguments.name != "harnesscpp") {
          return schemacpp::fail("only the name harnesscpp has a code");
        }
        return LookupResult{.code = std::string{lookup_code}};
      });
  if (!registration) {
    return report_error("ToolRegistry::add", registration.error());
  }

  auto conversation = harnesscpp::Conversation::create({
      .system_prompt = "You are a deterministic protocol conformance agent. Follow "
                       "the instructions exactly and answer briefly.",
  });
  if (const int status = run_streamed_tool_turn(harness, conversation); status != 0) {
    return status;
  }
  return run_restored_follow_up(harness, conversation);
}

} // namespace

int main() { return run_smoke(); }
