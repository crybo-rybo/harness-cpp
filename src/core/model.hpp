#pragma once

#include <cstddef>
#include <harnesscpp/config.hpp>
#include <harnesscpp/events.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

// Immutable collections shared across threads and turns. One shared pointer
// covers the whole vector rather than each element, so handing a snapshot to
// another turn costs a refcount bump instead of copying every message.
using HistorySnapshot = std::shared_ptr<const std::vector<Message>>;
// Tools reach a provider adapter as exactly what the host registered, so the
// public ToolDefinition is the wire-facing schema type as well.
using SchemaSnapshot = std::shared_ptr<const std::vector<ToolDefinition>>;

// How a typed turn asks for its answer, fixed when the turn is accepted.
struct AnswerFormat {
  std::string name{};
  std::string description{};
  // The host's schema in its own order, which a correction quotes to the model.
  schemacpp::Json schema{};
  // The schema as the dialect sends it.
  schemacpp::Json wire_schema{};
  // Sends OpenAI's `strict: true`.
  bool strict{};
  // Whether one request can carry the format and offer tools. Where it cannot, the
  // machine runs the tool rounds first and asks for the answer in a request of its
  // own.
  bool beside_tools{};
};

struct ModelRequest {
  std::string system_prompt{};
  // The Conversation's committed history as of send time, immutable for as long
  // as this request lives. The pump copies the Conversation's block before
  // appending while any request still points at this one.
  HistorySnapshot history{};
  // What this turn adds on top of the history: the user message, then one pair
  // of messages per tool round. Owned by the turn machine alone.
  std::vector<Message> messages{};
  SchemaSnapshot tools{};
  // The format this request constrains the model's reply to, or null for free text.
  std::shared_ptr<const AnswerFormat> answer_format{};
  // Disables further tool calls on the wire once a turn exhausts its per-turn
  // tool-call budget. Ignored when no tools are offered.
  bool disable_tools{false};
  // The Conversation's own as of send time, or the Harness's where it sets none.
  std::string model{};
  SamplingConfig sampling{.max_tokens = 1024};

  [[nodiscard]] std::size_t message_count() const noexcept {
    return (history ? history->size() : 0U) + messages.size();
  }
};

// What the provider said about a response it or the model declined to give. Either
// text may be empty; `message` is raw provider text and `detail` a sanitized token.
struct ModelRefusal {
  std::string message{};
  std::string detail{};
};

struct ModelResponse {
  std::vector<ContentBlock> content{};
  FinishReason finish_reason{FinishReason::unknown};
  // Set beside FinishReason::length when the context window, and not the requested
  // token limit, ended the response.
  bool context_window_exceeded{};
  // Engaged when the response is a refusal, whatever content came before it. The
  // turn then fails, so no FinishReason stands for it.
  std::optional<ModelRefusal> refusal{};
  // Claude gave up on making its output match the answer format or a strict tool's
  // schema. Nothing in the response may be used, its tool calls included.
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

} // namespace harnesscpp::detail
