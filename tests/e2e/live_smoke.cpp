#include <chrono>
#include <cstdlib>
#include <expected>
#include <harness/harness.hpp>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

// Only the reflected lookup tool knows this code, so a reply containing it proves
// the tool result reached the model.
constexpr std::string_view lookup_code = "KESTREL-7319";

int lookup_calls = 0;
std::string last_lookup_name;

struct LookupResult {
  std::string code{};
};

[[= schemacpp::tool{
    "Return the secret code for a name. The code cannot be known without calling "
    "this tool."}]] schemacpp::Result<LookupResult>
    e2e_lookup_code([[= schemacpp::description{
        "The name to look up"}]] std::string name) {
  ++lookup_calls;
  last_lookup_name = name;
  if (name != "harness") {
    return schemacpp::fail("only the name harness has a code");
  }
  return LookupResult{.code = std::string{lookup_code}};
}

[[nodiscard]] std::string environment(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string{} : std::string{value};
}

[[nodiscard]] int report_error(const std::string_view operation,
                               const harness::Error& error) {
  std::cerr << operation << " failed: " << harness::describe(error) << '\n';
  return 1;
}

[[nodiscard]] int report_failure(const std::string_view step,
                                 const std::string_view message) {
  std::cerr << step << ": " << message << '\n';
  return 1;
}

[[nodiscard]] std::expected<harness::AgentConfig, std::string>
config_from_environment() {
  auto base_url = environment("HARNESS_E2E_BASE_URL");
  auto model = environment("HARNESS_E2E_MODEL");
  if (base_url.empty() || model.empty()) {
    return std::unexpected("Set HARNESS_E2E_BASE_URL and HARNESS_E2E_MODEL");
  }
  const auto dialect_name = environment("HARNESS_E2E_DIALECT");
  if (!dialect_name.empty() && dialect_name != "openai" &&
      dialect_name != "anthropic") {
    return std::unexpected("HARNESS_E2E_DIALECT must be openai or anthropic, not " +
                           dialect_name);
  }
  const bool anthropic = dialect_name == "anthropic";
  auto api_key = environment("HARNESS_E2E_API_KEY");
  if (anthropic && api_key.empty()) {
    return std::unexpected(
        "HARNESS_E2E_DIALECT=anthropic requires HARNESS_E2E_API_KEY");
  }
  return harness::AgentConfig{
      .base_url = std::move(base_url),
      .api_key = std::move(api_key),
      .model = std::move(model),
      .dialect = anthropic ? harness::ProviderDialect::anthropic
                           : harness::ProviderDialect::openai_compatible,
      .system_prompt = "You are a deterministic protocol conformance agent. Follow "
                       "the instructions exactly and answer briefly.",
      .sampling =
          {
              .temperature = anthropic ? std::nullopt : std::optional{0.0},
              .max_tokens = 512,
          },
      .reasoning_mode = anthropic ? harness::ReasoningMode::provider_default
                                  : harness::ReasoningMode::disabled,
      .timeouts =
          {
              .connect = std::chrono::seconds{5},
              .transfer = std::chrono::seconds{120},
          },
      .max_tool_rounds = 2,
  };
}

[[nodiscard]] int run_smoke() {
  auto config = config_from_environment();
  if (!config) {
    std::cerr << config.error() << '\n';
    return 2;
  }
  auto agent = harness::Agent::create(std::move(*config));
  if (!agent) {
    return report_error("Agent::create", agent.error());
  }
  if (auto added = agent->tools().add<^^e2e_lookup_code>(); !added) {
    return report_error("ToolRegistry::add", added.error());
  }

  std::string streamed;
  const auto first = agent->run(
      "Call e2e_lookup_code with name \"harness\" now. After its result, reply with "
      "only the code it returned.",
      [&streamed](const std::string_view delta) { streamed.append(delta); });
  if (!first) {
    return report_error("Streamed tool run", first.error());
  }
  if (first->tool_call_count != 1 || lookup_calls != 1) {
    return report_failure(
        "Streamed tool run",
        "expected one reflected e2e_lookup_code invocation, observed tool_call_count=" +
            std::to_string(first->tool_call_count) +
            " handler_calls=" + std::to_string(lookup_calls));
  }
  if (last_lookup_name != "harness") {
    return report_failure("Streamed tool run",
                          "expected argument name=\"harness\", observed \"" +
                              last_lookup_name + "\"");
  }
  if (streamed.empty()) {
    return report_failure("Streamed tool run", "on_text callback received no text");
  }
  if (!first->text.contains(lookup_code) || !streamed.contains(lookup_code)) {
    return report_failure("Streamed tool run", "unexpected final text: " + first->text);
  }
  std::cout << "Streamed tool run passed with " << streamed.size()
            << " streamed byte(s).\n";

  const auto follow_up = agent->run(
      "Do not call any tool. Repeat the code that e2e_lookup_code returned earlier. "
      "Reply with only the code.");
  if (!follow_up) {
    return report_error("History follow-up", follow_up.error());
  }
  if (follow_up->tool_call_count != 0 || lookup_calls != 1) {
    return report_failure("History follow-up", "the model called a tool again");
  }
  if (!follow_up->text.contains(lookup_code)) {
    return report_failure("History follow-up",
                          "unexpected final text: " + follow_up->text);
  }
  std::cout << "History follow-up passed over " << agent->messages().size()
            << " committed message(s).\n";
  return 0;
}

} // namespace

int main() { return run_smoke(); }
