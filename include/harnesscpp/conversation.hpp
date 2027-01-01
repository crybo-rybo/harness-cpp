#pragma once

#include <cstddef>
#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool_registry.hpp>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <vector>

namespace harnesscpp {

/// Per-conversation sampling values. Each unset field inherits the corresponding
/// value from the Harness's SamplingConfig, including a custom or unset token limit.
struct SamplingOverrides {
  /// Overrides SamplingConfig::temperature.
  std::optional<double> temperature{};
  /// Overrides SamplingConfig::top_p.
  std::optional<double> top_p{};
  /// Overrides SamplingConfig::max_tokens.
  std::optional<std::uint32_t> max_tokens{};
  /// Overrides SamplingConfig::seed.
  std::optional<std::uint32_t> seed{};
};

/// What the host configures for one Conversation.
///
/// `model` and `tools` each replace the Harness's own for this conversation when set;
/// `sampling` overrides individual fields of Config::sampling, leaving unset fields
/// to inherit from the Harness. Whatever is left unset falls back to the Harness, so
/// characters with different models, sampling and tools share one Harness.
/// Harness::send() checks them for its dialect.
///
/// Move-only, because a ToolRegistry is.
struct ConversationConfig {
  /// Optional instruction sent ahead of the conversation history. It is the only
  /// member that Conversation::to_json() stores.
  std::string system_prompt{};
  /// Model identifier used instead of Config::model.
  std::optional<std::string> model{};
  /// Per-field sampling overrides on top of Config::sampling.
  ///
  /// Each field set here overrides the corresponding field of Config::sampling; any
  /// field left unset inherits the Harness's value. Setting only
  /// `SamplingOverrides{.temperature = 0.8}`, for example, keeps Config::sampling's
  /// `max_tokens`, `top_p` and `seed` on both Anthropic and OpenAI-compatible
  /// dialects.
  std::optional<SamplingOverrides> sampling{};
  /// Tools offered instead of Harness::tools(). An empty registry offers none.
  ///
  /// A tool outside this registry is neither offered nor callable. Names have to be
  /// unique only within one registry, so two characters can each have a `trade` tool
  /// that acts for its own owner. A provider can refuse history that holds calls to a
  /// tool the request no longer offers.
  ///
  /// The registry shares ownership of a toolbox. An object that owns this Conversation
  /// must therefore not be a toolbox in it, or neither is ever destroyed; keep the two
  /// side by side.
  std::optional<ToolRegistry> tools{};
};

/// Move-only owner of committed model conversation history.
///
/// A Conversation may have at most one queued or active turn. History is committed
/// transactionally when Harness::update() processes a successful terminal event, before
/// any on_finished delivery and whether or not one is supplied; failed and cancelled
/// turns do not modify it.
class Conversation final {
public:
  /// Creates an empty conversation.
  ///
  /// Harness::send() checks the system prompt against
  /// ResourceLimits::max_conversation_bytes together with the rest of the history.
  /// @param config Configuration, which config() can change later.
  /// @return A conversation with that configuration and empty history.
  [[nodiscard]] static Conversation create(ConversationConfig config = {});

  /// Restores committed history from a canonical document produced by to_json().
  ///
  /// The document holds the system prompt and the messages. The model, sampling and
  /// tools are host configuration and come back unset; set them through config().
  ///
  /// This operation has no Harness resource configuration and does not impose its
  /// byte limits. The host controls input size before parsing.
  /// @param json Versioned harness-cpp conversation document.
  /// @return The restored conversation, or ErrorCategory::invalid_config if the
  /// document is malformed, unsupported, or exceeds structural constraints.
  [[nodiscard]] static Result<Conversation> from_json(const schemacpp::Json& json);

  /// Destroys this handle and its committed history when no live turn retains the
  /// state.
  ~Conversation();

  /// Moves a conversation handle without changing its history.
  Conversation(Conversation&&) noexcept;

  /// Replaces this handle with a moved conversation.
  /// @return This conversation.
  Conversation& operator=(Conversation&&) noexcept;

  /// Conversations are not copyable.
  Conversation(const Conversation&) = delete;

  /// Conversations are not copy-assignable.
  Conversation& operator=(const Conversation&) = delete;

  /// Reports whether the committed message history is empty.
  /// @return true when there are no committed messages.
  [[nodiscard]] bool empty() const noexcept;

  /// Returns the number of committed messages, excluding the system prompt.
  /// @return Committed message count.
  [[nodiscard]] std::size_t message_count() const noexcept;

  /// Returns the committed message history, oldest first, excluding the system
  /// prompt.
  ///
  /// The reference is borrowed: it stays valid until the next Harness::update() that
  /// commits a turn into this Conversation, the next keep_last_turns(), or until this
  /// handle is moved or destroyed. Copy the messages to retain them. A moved-from
  /// handle returns an empty history.
  /// @return Committed messages in commit order.
  [[nodiscard]] const std::vector<Message>& messages() const noexcept;

  /// Returns the number of turns in the committed history.
  ///
  /// A turn starts at a user message that holds text rather than tool results, and
  /// runs to the next one, so it includes every tool call it made with its result.
  /// @return Committed turn count.
  [[nodiscard]] std::size_t turn_count() const noexcept;

  /// Keeps from the opening user message of the `count`-th turn from the end,
  /// dropping earlier messages.
  ///
  /// Only whole turns go, which keeps every tool call beside its result and the rest
  /// of the history valid to send. The system prompt stays. If a history restored via
  /// from_json() has leading non-user messages ahead of the kept turns, those leading
  /// messages are dropped as well; with fewer than `count` turns nothing changes, and
  /// `keep_last_turns(0)` clears all messages.
  ///
  /// A turn that is still running is not affected: it keeps the history it was sent
  /// with, and commits after the turns kept here.
  /// @param count Committed turns to keep; zero clears all messages.
  void keep_last_turns(std::size_t count);

  /// Returns the bytes that count against ResourceLimits::max_conversation_bytes:
  /// the system prompt plus the committed messages.
  /// @return Payload bytes, zero for a moved-from handle.
  [[nodiscard]] std::size_t payload_bytes() const noexcept;

  /// Returns this conversation's configuration, to read or to change.
  ///
  /// Harness::send() takes a snapshot, so a change applies from the next send() on
  /// and never to a turn already accepted.
  ///
  /// Must not be called on a moved-from Conversation.
  /// @return Mutable configuration for future turns.
  [[nodiscard]] ConversationConfig& config() noexcept;

  /// Returns this conversation's configuration.
  ///
  /// Must not be called on a moved-from Conversation.
  /// @return Read-only configuration.
  [[nodiscard]] const ConversationConfig& config() const noexcept;

  /// Reports whether a turn is queued or in flight on this Conversation.
  ///
  /// This is exactly the condition under which Harness::send() reports
  /// ErrorCategory::busy. A moved-from handle is never busy.
  /// @return true while a turn owns this Conversation.
  [[nodiscard]] bool busy() const noexcept;

  /// Serializes the last committed boundary as a canonical, versioned JSON document.
  ///
  /// Busy state, an active turn's uncommitted exchange, and every ConversationConfig
  /// member except the system prompt are deliberately excluded.
  /// @return The serialized document, or an error if the current state cannot be
  /// encoded.
  [[nodiscard]] Result<schemacpp::Json> to_json() const;

private:
  class Impl;

  explicit Conversation(std::shared_ptr<Impl> impl) noexcept;

  // Shared with every route whose turn is still running on this Conversation.
  std::shared_ptr<Impl> impl_;

  friend class Harness;
};

} // namespace harnesscpp
