#pragma once

#include "http.hpp"

#include <cstddef>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

// Anthropic reasoning blocks carried verbatim within a single run and dropped on
// commit.
struct ThinkingText {
  std::string thinking{};
  std::string signature{};
};

struct RedactedThinking {
  std::string data{};
};

struct ThinkingBlock {
  std::size_t position{};
  std::variant<ThinkingText, RedactedThinking> value{};
};

struct MessageThinking {
  std::size_t message{};
  std::vector<ThinkingBlock> blocks{};
};

// One model request with non-owning views of committed history and registered tools,
// plus the staged messages and intra-turn thinking of the active run.
struct ModelRequest {
  std::string_view system_prompt{};
  std::span<const Message> history{};
  std::vector<Message> messages{};
  std::vector<MessageThinking> thinking{};
  std::span<const RegisteredTool> tools{};
  bool disable_tools{false};
  std::string_view model{};
  SamplingConfig sampling{};

  [[nodiscard]] std::size_t message_count() const noexcept {
    return history.size() + messages.size();
  }
};

struct ModelRefusal {
  std::string message{};
  std::string detail{};
};

struct ModelResponse {
  std::vector<ContentBlock> content{};
  std::vector<ThinkingBlock> thinking{};
  FinishReason finish_reason{FinishReason::unknown};
  bool context_window_exceeded{};
  std::optional<ModelRefusal> refusal{};
  bool schema_enforcement_failed{};
  std::string schema_enforcement_message{};
  Usage usage{};
  std::string provider_request_id{};
};

[[nodiscard]] inline std::size_t
saturating_payload_add(const std::size_t left, const std::size_t right) noexcept {
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  return right > maximum - left ? maximum : left + right;
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const TextBlock& block) noexcept {
  return block.text.size();
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const ToolCallBlock& block) noexcept {
  return saturating_payload_add(
      saturating_payload_add(block.id.size(), block.name.size()),
      block.arguments.text.size());
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const ToolResultBlock& block) noexcept {
  return saturating_payload_add(
      saturating_payload_add(block.tool_call_id.size(), block.result.text.size()),
      sizeof(bool));
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const ContentBlock& block) noexcept {
  return std::visit([](const auto& value) { return content_payload_bytes(value); },
                    block);
}

[[nodiscard]] inline std::size_t
message_payload_bytes(const Message& message) noexcept {
  std::size_t total = 0;
  for (const auto& block : message.content) {
    total = saturating_payload_add(total, content_payload_bytes(block));
  }
  return total;
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const ThinkingText& block) noexcept {
  return saturating_payload_add(block.thinking.size(), block.signature.size());
}

[[nodiscard]] inline std::size_t
content_payload_bytes(const RedactedThinking& block) noexcept {
  return block.data.size();
}

[[nodiscard]] inline std::size_t
thinking_payload_bytes(const std::vector<ThinkingBlock>& blocks) noexcept {
  std::size_t total = 0;
  for (const auto& block : blocks) {
    total = saturating_payload_add(
        total,
        std::visit([](const auto& value) { return content_payload_bytes(value); },
                   block.value));
  }
  return total;
}

struct ProviderTextDelta {
  std::string text{};
};

struct ProviderCompleted {
  ModelResponse response{};
};

using ProviderEvent = std::variant<ProviderTextDelta, ProviderCompleted>;

struct AnthropicProviderDecodeState {
  std::optional<std::size_t> active_content_index{};
  bool message_started{false};
  bool finish_observed{false};
};

struct OpenAiToolDecodeState {
  std::size_t index{};
  std::string id{};
  std::string name{};
  std::string arguments{};
  bool typed{false};
};

struct OpenAiProviderDecodeState {
  std::string chunk_id{};
  std::vector<OpenAiToolDecodeState> tool_calls{};
  bool finish_observed{false};
};

using ProviderDialectDecodeState =
    std::variant<std::monostate, AnthropicProviderDecodeState,
                 OpenAiProviderDecodeState>;

struct ProviderDecodeState {
  ModelResponse response{};
  std::size_t max_tool_arguments_bytes{std::numeric_limits<std::size_t>::max()};
  bool completed{false};
  ProviderDialectDecodeState dialect{};
};

class ProviderAdapter {
public:
  virtual ~ProviderAdapter() = default;

  [[nodiscard]] virtual Result<HttpRequest>
  make_request(const AgentConfig& config, const ModelRequest& request) const = 0;

  [[nodiscard]] virtual Status
  parse_stream_event(std::string_view event_name, std::string_view data,
                     ProviderDecodeState& state,
                     std::vector<ProviderEvent>& out) const = 0;
};

[[nodiscard]] std::unique_ptr<ProviderAdapter>
make_provider_adapter(ProviderDialect dialect);

} // namespace harnesscpp::detail
