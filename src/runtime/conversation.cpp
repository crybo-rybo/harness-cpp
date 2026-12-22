#include "runtime/state.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp {
namespace {

[[nodiscard]] bool opens_turn(const Message& message) noexcept {
  return message.role == Role::user &&
         std::ranges::none_of(message.content, [](const ContentBlock& block) {
           return std::holds_alternative<ToolResultBlock>(block);
         });
}

} // namespace

Conversation::Conversation(std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

Conversation::~Conversation() = default;
Conversation::Conversation(Conversation&&) noexcept = default;
Conversation& Conversation::operator=(Conversation&&) noexcept = default;

Conversation Conversation::create(ConversationConfig config) {
  auto impl = std::make_shared<Impl>();
  impl->config = std::move(config);
  return Conversation{std::move(impl)};
}

bool Conversation::empty() const noexcept {
  return impl_ == nullptr || impl_->messages->empty();
}

std::size_t Conversation::message_count() const noexcept {
  return impl_ == nullptr ? 0 : impl_->messages->size();
}

const std::vector<Message>& Conversation::messages() const noexcept {
  static const std::vector<Message> none{};
  return impl_ == nullptr ? none : *impl_->messages;
}

std::size_t Conversation::turn_count() const noexcept {
  return static_cast<std::size_t>(std::ranges::count_if(messages(), opens_turn));
}

void Conversation::keep_last_turns(std::size_t count) {
  const auto& history = messages();
  auto first = history.end();
  while (count > 0 && first != history.begin()) {
    --first;
    if (opens_turn(*first)) {
      --count;
    }
  }
  if (first != history.begin()) {
    impl_->replace_history({first, history.end()});
  }
}

std::size_t Conversation::payload_bytes() const noexcept {
  return impl_ == nullptr ? 0 : impl_->payload_bytes();
}

ConversationConfig& Conversation::config() noexcept {
  assert(impl_ != nullptr);
  return impl_->config;
}

const ConversationConfig& Conversation::config() const noexcept {
  assert(impl_ != nullptr);
  return impl_->config;
}

bool Conversation::busy() const noexcept { return impl_ != nullptr && impl_->busy; }

} // namespace harnesscpp
