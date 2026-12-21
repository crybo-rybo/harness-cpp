#include "core/schemacpp.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "runtime/state.hpp"

#include <cstdint>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <memory>
#include <schemacpp/annotations.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp {
namespace {

constexpr std::uint64_t conversation_document_version = 1;

// Version 1 requires every member, including those with C++ initializers.
struct ConversationDocument {
  std::vector<Message> messages;
  std::string system_prompt;
  std::uint64_t version;
};

// The same document borrowed from a Conversation for encoding, member for member.
struct ConversationDocumentView {
  const std::vector<Message>& messages;
  std::string_view system_prompt;
  std::uint64_t version;
};

// Read before the document itself, so a document from another version reports its
// version rather than whatever shape difference it has from this one.
struct[[= schemacpp::ignore_unknown]] ConversationDocumentHeader {
  std::uint64_t version;
};

[[nodiscard]] Error invalid_document(std::string message) {
  return detail::make_error(ErrorCategory::invalid_config, std::move(message));
}

[[nodiscard]] Error invalid_document(const schemacpp::Error& error) {
  auto reported =
      invalid_document(detail::describe_codec_failure("Conversation document", error));
  reported.json_location = error.location;
  return reported;
}

// These rules apply to stored conversations in both directions. Committed
// messages enter impl_->messages only through canonicalizing paths
// (TurnMachine, tool dispatch and Conversation::from_json); any future API
// letting hosts construct or append messages directly must canonicalize
// arguments and results on entry so to_json() keeps its canonical output under
// JsonSpelling::verbatim.
[[nodiscard]] Status validate_block(const TextBlock& block, Role) {
  if (block.text.empty()) {
    return std::unexpected(
        invalid_document("Text block field 'text' must not be empty"));
  }
  return {};
}

[[nodiscard]] Status validate_block(const ToolCallBlock& block, const Role role) {
  if (role != Role::assistant) {
    return std::unexpected(
        invalid_document("Tool-call blocks require the assistant role"));
  }
  if (block.id.empty()) {
    return std::unexpected(
        invalid_document("Tool-call block field 'id' must not be empty"));
  }
  if (block.name.empty()) {
    return std::unexpected(
        invalid_document("Tool-call block field 'name' must not be empty"));
  }
  // Decoded arguments are canonical text by now, and encoding validates the
  // stored text as it splices it, so the first byte is all that is left to check.
  if (!detail::json_root_is_object(block.arguments.text)) {
    return std::unexpected(
        invalid_document("Tool-call block field 'arguments' must be an object"));
  }
  return {};
}

[[nodiscard]] Status validate_block(const ToolResultBlock& block, const Role role) {
  if (role != Role::user) {
    return std::unexpected(
        invalid_document("Tool-result blocks require the user role"));
  }
  if (block.tool_call_id.empty()) {
    return std::unexpected(
        invalid_document("Tool-result block field 'tool_call_id' must not be empty"));
  }
  return {};
}

[[nodiscard]] Status validate_messages(const std::vector<Message>& messages) {
  for (const auto& message : messages) {
    if (message.content.empty()) {
      return std::unexpected(
          invalid_document("Conversation message content must not be empty"));
    }
    for (const auto& block : message.content) {
      auto status = std::visit(
          [&message](const auto& value) { return validate_block(value, message.role); },
          block);
      if (!status) {
        return status;
      }
    }
  }
  return {};
}

} // namespace

Result<schemacpp::Json> Conversation::to_json() const {
  if (impl_ == nullptr) {
    return std::unexpected(
        detail::make_error(ErrorCategory::invalid_state, "Conversation is inactive"));
  }
  if (auto status = validate_messages(*impl_->messages); !status) {
    return std::unexpected(std::move(status.error()));
  }
  // The turn machine and dispatch store canonical arguments and results, as
  // does restore. Verbatim still checks their syntax and depth in the document.
  auto encoded = schemacpp::encode(
      ConversationDocumentView{
          .messages = *impl_->messages,
          .system_prompt = impl_->config.system_prompt,
          .version = conversation_document_version,
      },
      {.json = schemacpp::JsonSpelling::verbatim});
  if (!encoded) {
    return std::unexpected(invalid_document(encoded.error()));
  }
  return std::move(*encoded);
}

Result<Conversation> Conversation::from_json(const schemacpp::Json& json) {
  auto root = schemacpp::JsonView::parse(json);
  if (!root) {
    return std::unexpected(invalid_document(root.error()));
  }
  auto header = schemacpp::decode<ConversationDocumentHeader>(*root);
  if (!header) {
    return std::unexpected(invalid_document(header.error()));
  }
  if (header->version != conversation_document_version) {
    return std::unexpected(
        invalid_document("Conversation document version is not supported"));
  }
  auto document = schemacpp::decode<ConversationDocument>(
      *root, {.canonicalize_json = true, .require_all_members = true});
  if (!document) {
    return std::unexpected(invalid_document(document.error()));
  }
  if (auto status = validate_messages(document->messages); !status) {
    return std::unexpected(std::move(status.error()));
  }

  auto impl = std::make_shared<Impl>();
  impl->config.system_prompt = std::move(document->system_prompt);
  // Every counted byte is resident in the parsed document, so the sum cannot
  // overflow; saturation only keeps the arithmetic obviously total.
  impl->payload_bytes = impl->config.system_prompt.size();
  for (const auto& message : document->messages) {
    impl->payload_bytes = detail::saturating_payload_add(
        impl->payload_bytes, detail::message_payload_bytes(message));
  }
  *impl->messages = std::move(document->messages);
  return Conversation{std::move(impl)};
}

} // namespace harnesscpp
