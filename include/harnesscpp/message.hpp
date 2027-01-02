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
/// Messages are committed transactionally when Agent::run() succeeds, so messages
/// observed through Agent::messages() are part of the history the next run sends.
///
/// Message is a reflected value that round-trips through schemacpp::encode() and
/// schemacpp::decode().
struct Message {
  /// Author of this message.
  Role role{Role::user};
  /// Ordered content blocks, as the provider dialect reported or harness-cpp produced
  /// them.
  std::vector<ContentBlock> content{};
};

} // namespace harnesscpp
