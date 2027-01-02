#include <chrono>
#include <concepts>
#include <cstddef>
#include <functional>
#include <harnesscpp/harnesscpp.hpp>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

static_assert(harnesscpp::version == "0.15.0");

constexpr std::size_t kibibyte = 1024;
static_assert(harnesscpp::AgentLimits{}.max_sse_event_bytes == 256 * kibibyte);
static_assert(harnesscpp::AgentLimits{}.max_response_bytes == 8 * kibibyte * kibibyte);
static_assert(harnesscpp::AgentLimits{}.max_tool_arguments_bytes ==
              kibibyte * kibibyte);
static_assert(harnesscpp::AgentLimits{}.max_tool_result_bytes ==
              4 * kibibyte * kibibyte);
static_assert(harnesscpp::AgentLimits{}.max_conversation_bytes ==
              16 * kibibyte * kibibyte);
static_assert(harnesscpp::SamplingConfig{.temperature = 0.5}.max_tokens == 4096);
static_assert(harnesscpp::TransportTimeouts{}.connect == std::chrono::seconds{10});
static_assert(harnesscpp::TransportTimeouts{}.idle == std::chrono::seconds{120});
static_assert(!harnesscpp::TransportTimeouts{}.transfer.has_value());

static_assert(std::is_default_constructible_v<harnesscpp::ToolRegistry>);
static_assert(std::is_move_constructible_v<harnesscpp::ToolRegistry>);
static_assert(std::is_move_assignable_v<harnesscpp::ToolRegistry>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolRegistry>);
static_assert(!std::is_copy_assignable_v<harnesscpp::ToolRegistry>);

static_assert(std::is_move_constructible_v<harnesscpp::Agent>);
static_assert(std::is_move_assignable_v<harnesscpp::Agent>);
static_assert(!std::is_copy_constructible_v<harnesscpp::Agent>);
static_assert(!std::is_copy_assignable_v<harnesscpp::Agent>);

static_assert(requires(harnesscpp::Agent& agent, const harnesscpp::Agent& view,
                       std::string_view prompt,
                       std::move_only_function<void(std::string_view)> on_text) {
  { agent.tools() } noexcept -> std::same_as<harnesscpp::ToolRegistry&>;
  { view.tools() } noexcept -> std::same_as<const harnesscpp::ToolRegistry&>;
  { agent.run(prompt) } -> std::same_as<harnesscpp::Result<harnesscpp::Reply>>;
  {
    agent.run(prompt, std::move(on_text))
  } -> std::same_as<harnesscpp::Result<harnesscpp::Reply>>;
  { agent.reset() } noexcept -> std::same_as<void>;
  { view.messages() } noexcept -> std::same_as<const std::vector<harnesscpp::Message>&>;
});

[[= schemacpp::tool{"Track an order"}]] std::string order_status(int order_id) {
  return order_id == 1042 ? "Out for delivery" : "Order not found";
}

int main() {
  const harnesscpp::AgentConfig defaults{};
  if (!defaults.tls_verify_peer || defaults.max_tool_rounds != 8 ||
      defaults.max_tool_calls_per_run != 32 ||
      defaults.dialect != harnesscpp::ProviderDialect::openai_compatible) {
    return 1;
  }

  harnesscpp::ToolRegistry tools;
  if (!tools.add<^^order_status>() || !tools.contains("order_status") ||
      tools.size() != 1) {
    return 2;
  }
  if (harnesscpp::to_string(harnesscpp::ErrorCategory::rate_limit) != "rate_limit" ||
      harnesscpp::to_string(harnesscpp::FinishReason::completed) != "completed") {
    return 3;
  }
  const auto described = harnesscpp::describe(harnesscpp::Error{
      .category = harnesscpp::ErrorCategory::protocol,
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
