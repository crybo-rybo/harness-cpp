#pragma once

#include <cstdint>
#include <schemacpp/annotations.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <variant>
#include <vector>

namespace harnesscpp {

/// Author of a committed message.
enum class Role : std::uint8_t {
  /// The host application, including tool results returned to the model.
  user,
  /// The model.
  assistant,
};

/// Plain text content.
struct[[= schemacpp::tag{"text"}]] TextBlock {
  /// UTF-8 text.
  std::string text{};
};

/// A model-issued tool call, which appears only in assistant messages.
struct[[= schemacpp::tag{"tool_call"}]] ToolCallBlock {
  /// Provider-assigned call identifier, unique within the turn.
  std::string id{};
  /// Tool name requested by the model.
  std::string name{};
  /// Canonical JSON object passed to the tool handler, or `{}` in place of arguments
  /// that were not one.
  schemacpp::Json arguments{};
};

/// The result returned to the model for one tool call, which appears only in user
/// messages.
struct[[= schemacpp::tag{"tool_result"}]] ToolResultBlock {
  /// Identifier of the ToolCallBlock this result answers.
  std::string tool_call_id{};
  /// Canonical JSON result. A request sends a string as the text it holds, and any
  /// other value as this JSON.
  schemacpp::Json result{};
  /// Whether the result reports a tool failure rather than a value.
  bool is_error{false};
};

/// One piece of a message's content.
///
/// This is a reflected tagged variant: schemacpp::encode() writes a block as
/// an object whose `"type"` member is its alternative's tag (`"text"`,
/// `"tool_call"`, or `"tool_result"`), and schemacpp::decode() selects the
/// alternative by that member.
using ContentBlock = std::variant<TextBlock, ToolCallBlock, ToolResultBlock>;

/// One committed conversation message.
///
/// Messages are committed transactionally at a turn's successful terminal event, so a
/// message observed through Conversation::messages() is already part of the history
/// the next request will send.
///
/// A Message is a reflected value: a host can write one with
/// schemacpp::encode() and read it back with schemacpp::decode(). That
/// encoding is the per-message shape of the Conversation::to_json() document, with
/// `arguments` and `result` spliced as JSON values rather than quoted. Every member
/// has an initializer, so decode() uses it for absent members by default.
/// Conversation::from_json() enables `require_all_members` and `canonicalize_json`
/// to require explicit fields and normalize `arguments` and `result`. harness-cpp then
/// checks role and block rules.
struct Message {
  /// Author of this message.
  Role role{Role::user};
  /// Ordered content blocks, as the provider dialect reported or harness-cpp produced
  /// them.
  std::vector<ContentBlock> content{};
};

} // namespace harnesscpp
