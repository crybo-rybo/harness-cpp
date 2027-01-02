#include <chrono>
#include <concepts>
#include <cstddef>
#include <functional>
#include <harness/harness.hpp>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

static_assert(harness::version == "0.17.0");
static_assert(HARNESS_VERSION_MAJOR == 0);
static_assert(HARNESS_VERSION_MINOR == 17);
static_assert(HARNESS_VERSION_PATCH == 0);
static_assert(HARNESS_VERSION == 1700);

constexpr std::size_t kibibyte = 1024;
static_assert(harness::AgentLimits{}.max_sse_event_bytes == 256 * kibibyte);
static_assert(harness::AgentLimits{}.max_response_bytes == 8 * kibibyte * kibibyte);
static_assert(harness::AgentLimits{}.max_tool_arguments_bytes == kibibyte * kibibyte);
static_assert(harness::AgentLimits{}.max_tool_result_bytes == 4 * kibibyte * kibibyte);
static_assert(harness::AgentLimits{}.max_conversation_bytes ==
              16 * kibibyte * kibibyte);
static_assert(harness::SamplingConfig{.temperature = 0.5}.max_tokens == 4096);
static_assert(harness::TransportTimeouts{}.connect == std::chrono::seconds{10});
static_assert(harness::TransportTimeouts{}.idle == std::chrono::seconds{120});
static_assert(!harness::TransportTimeouts{}.transfer.has_value());

static_assert(std::is_default_constructible_v<harness::ToolRegistry>);
static_assert(std::is_move_constructible_v<harness::ToolRegistry>);
static_assert(std::is_move_assignable_v<harness::ToolRegistry>);
static_assert(!std::is_copy_constructible_v<harness::ToolRegistry>);
static_assert(!std::is_copy_assignable_v<harness::ToolRegistry>);

static_assert(std::is_move_constructible_v<harness::Agent>);
static_assert(std::is_move_assignable_v<harness::Agent>);
static_assert(!std::is_copy_constructible_v<harness::Agent>);
static_assert(!std::is_copy_assignable_v<harness::Agent>);

static_assert(requires(harness::Agent& agent, const harness::Agent& view,
                       std::string_view prompt,
                       std::move_only_function<void(std::string_view)> on_text) {
  { agent.tools() } noexcept -> std::same_as<harness::ToolRegistry&>;
  { view.tools() } noexcept -> std::same_as<const harness::ToolRegistry&>;
  { agent.run(prompt) } -> std::same_as<harness::Result<harness::Reply>>;
  {
    agent.run(prompt, std::move(on_text))
  } -> std::same_as<harness::Result<harness::Reply>>;
  { agent.reset() } noexcept -> std::same_as<void>;
  { view.messages() } noexcept -> std::same_as<const std::vector<harness::Message>&>;
});

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  const harness::AgentConfig defaults{};
  if (!defaults.tls_verify_peer || defaults.max_tool_rounds != 8 ||
      defaults.max_tool_calls_per_run != 32 ||
      defaults.dialect != harness::ProviderDialect::openai_compatible) {
    return 1;
  }

  harness::ToolRegistry tools;
  if (!tools.add<^^order_status>() || !tools.contains("order_status") ||
      tools.size() != 1) {
    return 2;
  }
  if (harness::to_string(harness::ErrorCategory::rate_limit) != "rate_limit" ||
      harness::to_string(harness::FinishReason::completed) != "completed") {
    return 3;
  }
  const auto described = harness::describe(harness::Error{
      .category = harness::ErrorCategory::protocol,
      .http_status = 404,
      .message = "not found",
      .provider_detail = "openai:not_found_error",
      .provider_request_id = "req_1",
  });
  if (described !=
      "protocol: not found (HTTP 404, openai:not_found_error, request req_1)") {
    return 4;
  }
  return 0;
}
