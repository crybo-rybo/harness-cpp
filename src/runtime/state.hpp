#pragma once

#include "core/model.hpp"

#include <cstddef>
#include <harnesscpp/conversation.hpp>
#include <memory>
#include <utility>
#include <vector>

namespace harnesscpp::detail {

struct ConversationState {
  ConversationConfig config{};
  // Committed history, held in one shared block. send() hands the request a
  // const view of it instead of copying every message, so the pump copies the
  // block before appending whenever an in-flight request still shares it.
  std::shared_ptr<std::vector<Message>> messages{
      std::make_shared<std::vector<Message>>()};
  // Every committed message. The system prompt is left out because the host can
  // change it at any time.
  std::size_t history_bytes{};
  bool busy{false};

  [[nodiscard]] std::size_t payload_bytes() const noexcept {
    return saturating_payload_add(config.system_prompt.size(), history_bytes);
  }

  // Always installs a new block, so a request still in flight keeps the one it was
  // sent with.
  void replace_history(std::vector<Message> history) {
    messages = std::make_shared<std::vector<Message>>(std::move(history));
    history_bytes = 0;
    for (const auto& message : *messages) {
      history_bytes =
          saturating_payload_add(history_bytes, message_payload_bytes(message));
    }
  }
};

} // namespace harnesscpp::detail

namespace harnesscpp {

// The public handle's state is the shared state itself, so a route holds the
// same block the handle does and every accessor is one hop away.
class Conversation::Impl final : public detail::ConversationState {};

} // namespace harnesscpp
