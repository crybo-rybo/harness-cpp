#include "runtime/state.hpp"

#include <cassert>
#include <cstddef>
#include <utility>
#include <vector>

namespace harnesscpp {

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
