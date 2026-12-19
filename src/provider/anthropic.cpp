#include "core/model.hpp"
#include "core/provider.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "provider/shared.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <scrydantic/annotations.hpp>
#include <scrydantic/codec.hpp>
#include <scrydantic/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scry::detail {
namespace {

// ---------------------------------------------------------------------------
// Request wire types and encoding
// ---------------------------------------------------------------------------

struct[[= scrydantic::tag{"text"}]] AnthropicText {
  std::string_view text;
};

struct[[= scrydantic::tag{"tool_use"}]] AnthropicToolUse {
  std::string_view id;
  std::string_view name;
  const scrydantic::Json& input;
};

// `content` is a JSON string holding the result document, not the document
// itself, which is why it is a string_view and `input` above is a Json.
struct[[= scrydantic::tag{"tool_result"}]] AnthropicToolResult {
  std::string_view tool_use_id;
  std::string_view content;
  bool is_error;
};

using AnthropicBlock =
    std::variant<AnthropicText, AnthropicToolUse, AnthropicToolResult>;

struct AnthropicMessage {
  Role role;
  std::vector<AnthropicBlock> content;
};

struct AnthropicTool {
  std::string_view name;
  std::string_view description;
  const scrydantic::Json& input_schema;
};

// `{"type":"any"}` requires the model to call one of the offered tools on a
// typed turn; `{"type":"none"}` disables further calls once an untyped turn
// spends its call budget.
struct AnthropicToolChoice {
  std::string_view type;
};

struct[[= scrydantic::skip_null]] AnthropicBody {
  std::string_view model;
  std::optional<std::uint32_t> max_tokens;
  std::optional<std::string_view> system;
  std::vector<AnthropicMessage> messages;
  std::optional<std::vector<AnthropicTool>> tools;
  std::optional<AnthropicToolChoice> tool_choice;
  std::optional<scrydantic::Json> temperature;
  std::optional<scrydantic::Json> top_p;
  bool stream;
};

[[nodiscard]] Result<AnthropicBlock> encode_content(const ContentBlock& block) {
  if (const auto* text = std::get_if<TextBlock>(&block)) {
    return AnthropicText{.text = text->text};
  }
  if (const auto* call = std::get_if<ToolCallBlock>(&block)) {
    return embedded_object_root(call->arguments.text,
                                "Tool input must be a JSON object")
        .transform([call] {
          return AnthropicBlock{AnthropicToolUse{
              .id = call->id, .name = call->name, .input = call->arguments}};
        });
  }
  const auto& result = std::get<ToolResultBlock>(block);
  return validate_json(result.result.text, ErrorCategory::invalid_config,
                       "Tool result must be valid JSON")
      .transform([&result] {
        return AnthropicBlock{AnthropicToolResult{
            .tool_use_id = result.tool_call_id,
            .content = result.result.text,
            .is_error = result.is_error,
        }};
      });
}

// The Messages API takes one message per role turn, so consecutive same-role
// messages are concatenated into a single content array rather than emitted as
// separate entries.
[[nodiscard]] Status append_message(std::vector<AnthropicMessage>& encoded,
                                    const Message& message) {
  if (encoded.empty() || encoded.back().role != message.role) {
    encoded.push_back(AnthropicMessage{.role = message.role, .content = {}});
  }
  auto& content = encoded.back().content;
  for (const auto& block : message.content) {
    auto wire = encode_content(block);
    if (!wire) {
      return std::unexpected(std::move(wire.error()));
    }
    content.push_back(std::move(*wire));
  }
  return {};
}

[[nodiscard]] Status append_tool(std::vector<AnthropicTool>& encoded,
                                 const ToolDefinition& tool) {
  return embedded_object_root(tool.input_schema.text,
                              "Tool input schema must be a JSON object")
      .transform([&] {
        encoded.push_back(AnthropicTool{
            .name = tool.name,
            .description = tool.description,
            .input_schema = tool.input_schema,
        });
      });
}

[[nodiscard]] Result<std::string> make_request_body(const Config& config,
                                                    const ModelRequest& request) {
  std::vector<AnthropicMessage> messages{};
  messages.reserve(request.message_count());
  if (auto status = for_each_request_message(request,
                                             [&messages](const Message& message) {
                                               return append_message(messages, message);
                                             });
      !status) {
    return std::unexpected(std::move(status.error()));
  }

  return encode_tools<AnthropicTool>(request, append_tool)
      .and_then([&](std::optional<std::vector<AnthropicTool>> tools) {
        const auto has_tools = tools.has_value() && !tools->empty();
        const auto& sampling = request.sampling;
        const AnthropicBody body{
            .model = config.model,
            .max_tokens = sampling.max_tokens,
            .system = request.system_prompt.empty()
                          ? std::nullopt
                          : std::optional<std::string_view>{request.system_prompt},
            .messages = std::move(messages),
            .tools = std::move(tools),
            .tool_choice = resolve_tool_choice<AnthropicToolChoice>(has_tools, request,
                                                                    "any", "none"),
            .temperature = sampling.temperature.transform(canonical_json_number),
            .top_p = sampling.top_p.transform(canonical_json_number),
            .stream = true,
        };
        return encode_request_body(body, "Anthropic");
      });
}

// ---------------------------------------------------------------------------
// Stream wire types and decoding
// ---------------------------------------------------------------------------

struct[[ = scrydantic::tag{"text"}, = scrydantic::ignore_unknown ]]
    AnthropicTextContent {
  std::string text;
};

struct[[ = scrydantic::tag{"tool_use"}, = scrydantic::ignore_unknown ]]
    AnthropicToolUseContent {
  std::string id;
  std::string name;
  scrydantic::Json input;
};

struct[[ = scrydantic::tag{"thinking"}, = scrydantic::ignore_unknown ]]
    AnthropicThinkingContent {
  std::string thinking;
};

struct[[ = scrydantic::tag{"redacted_thinking"}, = scrydantic::ignore_unknown ]]
    AnthropicRedactedThinkingContent {
  std::string data;
};

using AnthropicContent =
    std::variant<AnthropicTextContent, AnthropicToolUseContent,
                 AnthropicThinkingContent, AnthropicRedactedThinkingContent>;

struct[[ = scrydantic::ignore_unknown, = scrydantic::skip_null ]] AnthropicUsage {
  std::optional<std::uint64_t> input_tokens;
  std::optional<std::uint64_t> output_tokens;
};

enum class AnthropicMessageType : std::uint8_t { message };

struct[[ = scrydantic::ignore_unknown, = scrydantic::skip_null ]]
    AnthropicResponseMessage {
  AnthropicMessageType type;
  std::vector<AnthropicContent> content;
  std::optional<std::string> stop_reason;
  AnthropicUsage usage{};
};

struct[[ = scrydantic::ignore_unknown, = scrydantic::skip_null ]]
    AnthropicMessageDeltaBody {
  std::optional<std::string> stop_reason;
};

struct[[ = scrydantic::tag{"text_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicTextDelta {
  std::string text;
};

struct[[ = scrydantic::tag{"input_json_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicInputJsonDelta {
  std::string partial_json;
};

struct[[ = scrydantic::tag{"thinking_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicThinkingDelta {
  std::string thinking;
};

struct[[ = scrydantic::tag{"signature_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicSignatureDelta {
  std::string signature;
};

using AnthropicDelta = std::variant<AnthropicTextDelta, AnthropicInputJsonDelta,
                                    AnthropicThinkingDelta, AnthropicSignatureDelta>;

struct[[ = scrydantic::tag{"message_start"}, = scrydantic::ignore_unknown ]]
    AnthropicMessageStart {
  AnthropicResponseMessage message;
};

struct[[ = scrydantic::tag{"content_block_start"}, = scrydantic::ignore_unknown ]]
    AnthropicContentBlockStart {
  std::size_t index;
  AnthropicContent content_block;
};

struct[[ = scrydantic::tag{"content_block_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicContentBlockDelta {
  std::size_t index;
  AnthropicDelta delta;
};

struct[[ = scrydantic::tag{"content_block_stop"}, = scrydantic::ignore_unknown ]]
    AnthropicContentBlockStop {
  std::size_t index;
};

struct[[ = scrydantic::tag{"message_delta"}, = scrydantic::ignore_unknown ]]
    AnthropicMessageDelta {
  AnthropicMessageDeltaBody delta;
  AnthropicUsage usage{};
};

struct[[ = scrydantic::tag{"message_stop"}, = scrydantic::ignore_unknown ]]
    AnthropicMessageStop {};

struct[[ = scrydantic::tag{"error"}, = scrydantic::ignore_unknown ]]
    AnthropicErrorEvent {};

struct[[ = scrydantic::tag{"ping"}, = scrydantic::ignore_unknown ]] AnthropicPing {};

using AnthropicEvent =
    std::variant<AnthropicMessageStart, AnthropicContentBlockStart,
                 AnthropicContentBlockDelta, AnthropicContentBlockStop,
                 AnthropicMessageDelta, AnthropicMessageStop, AnthropicErrorEvent,
                 AnthropicPing>;

using OptionalBlock = Result<std::optional<ContentBlock>>;

[[nodiscard]] OptionalBlock to_content_block(AnthropicTextContent content, bool) {
  return ContentBlock{TextBlock{.text = std::move(content.text)}};
}

[[nodiscard]] OptionalBlock to_content_block(AnthropicToolUseContent content,
                                             const bool streaming_start) {
  // The captured input is the value's source slice without surrounding
  // whitespace, so an object starts with its brace.
  if (!content.input.text.starts_with('{')) {
    return err(ErrorCategory::protocol,
               "Anthropic tool_use input must be a JSON object");
  }
  return ContentBlock{ToolCallBlock{
      .id = std::move(content.id),
      .name = std::move(content.name),
      .arguments = streaming_start ? scrydantic::Json{} : std::move(content.input),
  }};
}

[[nodiscard]] OptionalBlock to_content_block(const AnthropicThinkingContent&, bool) {
  return std::nullopt;
}

[[nodiscard]] OptionalBlock to_content_block(const AnthropicRedactedThinkingContent&,
                                             bool) {
  return std::nullopt;
}

[[nodiscard]] AnthropicSkippedBlock
anthropic_skipped_block(const AnthropicContent& content) noexcept {
  if (std::holds_alternative<AnthropicThinkingContent>(content)) {
    return AnthropicSkippedBlock::thinking;
  }
  if (std::holds_alternative<AnthropicRedactedThinkingContent>(content)) {
    return AnthropicSkippedBlock::redacted_thinking;
  }
  return AnthropicSkippedBlock::none;
}

[[nodiscard]] FinishReason
decode_anthropic_finish(const std::optional<std::string_view> reason) {
  if (!reason) {
    return FinishReason::unknown;
  }
  if (*reason == "end_turn" || *reason == "stop_sequence") {
    return FinishReason::completed;
  }
  if (*reason == "max_tokens") {
    return FinishReason::length;
  }
  if (*reason == "tool_use") {
    return FinishReason::tool_use;
  }
  return FinishReason::unknown;
}

// Deliberately divergent from the OpenAI adapter: Anthropic reports usage
// incrementally, so a missing field preserves the previously observed count
// instead of zeroing it.
void apply_anthropic_usage(const AnthropicUsage& reported, Usage& usage) {
  if (reported.input_tokens) {
    usage.input_tokens = *reported.input_tokens;
  }
  if (reported.output_tokens) {
    usage.output_tokens = *reported.output_tokens;
  }
}

[[nodiscard]] bool known_event(const std::string_view name) noexcept {
  return std::ranges::contains(scrydantic::tags_v<AnthropicEvent>, name);
}

struct EventContext {
  const scrydantic::JsonView& root;
  ProviderDecodeState& state;
  AnthropicProviderDecodeState& decode;
  std::vector<ProviderEvent>& out;
};

[[nodiscard]] std::string
request_identifier(const scrydantic::JsonView& root,
                   const std::initializer_list<std::string_view> path) {
  return std::string{string_at(root, path).value_or("")};
}

// Appends a decoded block to the response, publishing any text it starts with.
// A skipped thinking block only counts toward the next block's index.
[[nodiscard]] Status push_block(AnthropicContent content, const bool streaming_start,
                                EventContext& context) {
  return std::visit(
             [streaming_start](auto& value) {
               return to_content_block(std::move(value), streaming_start);
             },
             content)
      .and_then([&](std::optional<ContentBlock> block) -> Status {
        if (!block) {
          ++context.decode.skipped_blocks;
          return {};
        }
        if (const auto* text = std::get_if<TextBlock>(&*block);
            text != nullptr && !text->text.empty()) {
          context.out.push_back(ProviderTextDelta{.text = text->text});
        }
        context.state.response.content.push_back(std::move(*block));
        context.state.semantic_output_consumed = true;
        return {};
      });
}

void apply_stop_reason(const std::optional<std::string>& reason,
                       EventContext& context) {
  context.state.response.finish_reason = decode_anthropic_finish(reason);
  context.decode.finish_observed = reason.has_value();
}

[[nodiscard]] Status handle(AnthropicMessageStart& event, EventContext& context) {
  if (context.decode.message_started) {
    return err(ErrorCategory::protocol,
               "Anthropic stream emitted more than one message_start");
  }
  auto& message = event.message;
  if (context.state.response.provider_request_id.empty()) {
    context.state.response.provider_request_id =
        request_identifier(context.root, {"message", "request_id"});
  }
  apply_anthropic_usage(message.usage, context.state.response.usage);
  apply_stop_reason(message.stop_reason, context);
  context.decode.message_started = true;
  for (auto& content : message.content) {
    if (auto status = push_block(std::move(content), false, context); !status) {
      return status;
    }
  }
  return {};
}

[[nodiscard]] Status handle(AnthropicContentBlockStart& event, EventContext& context) {
  if (!context.decode.message_started || context.decode.active_content_index ||
      context.decode.finish_observed) {
    return err(ErrorCategory::protocol,
               "Anthropic content block began outside the message lifecycle");
  }
  if (event.index !=
      context.state.response.content.size() + context.decode.skipped_blocks) {
    return err(ErrorCategory::protocol,
               "Anthropic content blocks did not begin in contiguous order");
  }
  const auto skipped = anthropic_skipped_block(event.content_block);
  if (auto status = push_block(std::move(event.content_block), true, context);
      !status) {
    return status;
  }
  context.decode.active_content_index = event.index;
  context.decode.active_skipped = skipped;
  return {};
}

// The active block, or null when it is a skipped thinking block. The active
// block is always the last to begin, so a response block is the last one.
[[nodiscard]] Result<ContentBlock*> indexed_block(const std::size_t index,
                                                  EventContext& context) {
  if (index >= context.state.response.content.size() + context.decode.skipped_blocks) {
    return err(ErrorCategory::protocol,
               "Anthropic content event referenced an unknown block");
  }
  if (context.decode.active_content_index != index) {
    return err(ErrorCategory::protocol,
               "Anthropic content event targeted a block that is not active");
  }
  if (context.decode.active_skipped != AnthropicSkippedBlock::none) {
    return nullptr;
  }
  return &context.state.response.content.back();
}

[[nodiscard]] Status apply_delta(AnthropicTextDelta& delta, ContentBlock* block,
                                 EventContext& context) {
  auto* destination = std::get_if<TextBlock>(block);
  if (destination == nullptr) {
    return err(ErrorCategory::protocol,
               "Anthropic text delta targeted a non-text block");
  }
  append_text_delta(destination->text, std::move(delta.text), context.state,
                    context.out);
  return {};
}

[[nodiscard]] Status apply_delta(const AnthropicInputJsonDelta& delta,
                                 ContentBlock* block, EventContext& context) {
  auto* destination = std::get_if<ToolCallBlock>(block);
  if (destination == nullptr) {
    return err(ErrorCategory::protocol,
               "Anthropic input JSON delta targeted a non-tool block");
  }
  if (auto status = append_tool_arguments(
          destination->arguments.text, delta.partial_json,
          context.state.max_tool_arguments_bytes,
          "Anthropic tool arguments exceed the configured byte limit");
      !status) {
    return status;
  }
  context.state.semantic_output_consumed = true;
  return {};
}

// Scry drops thinking text and signatures, so it keeps no thinking bytes and
// consumes no semantic output.
[[nodiscard]] Status skip_thinking_delta(const EventContext& context) {
  if (context.decode.active_skipped != AnthropicSkippedBlock::thinking) {
    return err(ErrorCategory::protocol,
               "Anthropic thinking delta targeted a non-thinking block");
  }
  return {};
}

[[nodiscard]] Status apply_delta(const AnthropicThinkingDelta&, ContentBlock*,
                                 EventContext& context) {
  return skip_thinking_delta(context);
}

[[nodiscard]] Status apply_delta(const AnthropicSignatureDelta&, ContentBlock*,
                                 EventContext& context) {
  return skip_thinking_delta(context);
}

[[nodiscard]] Status handle(AnthropicContentBlockDelta& event, EventContext& context) {
  return indexed_block(event.index, context).and_then([&](ContentBlock* block) {
    return std::visit([&](auto& delta) { return apply_delta(delta, block, context); },
                      event.delta);
  });
}

[[nodiscard]] Status handle(const AnthropicContentBlockStop& event,
                            EventContext& context) {
  return indexed_block(event.index, context)
      .and_then([&](ContentBlock* block) -> Status {
        if (auto* tool = std::get_if<ToolCallBlock>(block)) {
          if (auto status = finalize_tool_arguments(
                  tool->arguments.text,
                  "Anthropic streamed tool input must be a JSON object");
              !status) {
            return status;
          }
        }
        context.decode.active_content_index.reset();
        return {};
      });
}

[[nodiscard]] Status handle(const AnthropicMessageDelta& event, EventContext& context) {
  if (!context.decode.message_started || context.decode.active_content_index ||
      context.decode.finish_observed) {
    return err(ErrorCategory::protocol,
               "Anthropic message_delta violated the message lifecycle");
  }
  apply_stop_reason(event.delta.stop_reason, context);
  apply_anthropic_usage(event.usage, context.state.response.usage);
  return {};
}

[[nodiscard]] Status handle(const AnthropicMessageStop&, EventContext& context) {
  if (!context.decode.message_started || context.decode.active_content_index ||
      !context.decode.finish_observed) {
    return err(ErrorCategory::protocol,
               "Anthropic message_stop violated the message lifecycle");
  }
  complete_response(context.state, context.out);
  return {};
}

// The provider's message and the raw body are never surfaced: only the
// sanitized `error.type` token and the request identifier are read.
[[nodiscard]] Status handle(const AnthropicErrorEvent&, EventContext& context) {
  const auto type = error_token(context.root, "type").value_or("unknown_error");
  Error error = provider_error(
      error_category(type), "Anthropic stream returned an error", "anthropic:" + type);
  error.provider_request_id = request_identifier(context.root, {"request_id"});
  return std::unexpected(std::move(error));
}

[[nodiscard]] Status handle(const AnthropicPing&, EventContext&) { return {}; }

class AnthropicAdapter final : public ProviderAdapter {
public:
  [[nodiscard]] Result<TransportRequest>
  make_request(const Config& config, const ModelRequest& request) const override {
    return make_request_body(config, request).transform([&](std::string body) {
      return transport_request(
          config, endpoint_url(config.base_url, "/v1/messages"),
          {
              HttpHeader{.name = "content-type", .value = "application/json"},
              HttpHeader{.name = "x-api-key", .value = config.api_key},
              HttpHeader{.name = "anthropic-version", .value = "2023-06-01"},
              HttpHeader{.name = "accept", .value = "text/event-stream"},
          },
          std::move(body), "anthropic");
    });
  }

  // The two adjacent string views are the shape ProviderAdapter declares.
  // NOLINTBEGIN(bugprone-easily-swappable-parameters)
  [[nodiscard]] Status
  parse_stream_event(const std::string_view event_name, const std::string_view data,
                     ProviderDecodeState& state,
                     std::vector<ProviderEvent>& out) const override {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    return begin_event<AnthropicProviderDecodeState>(state, "Anthropic")
        .and_then([&](AnthropicProviderDecodeState* decode) -> Status {
          // An SSE event that carries a name names the Anthropic event and its
          // payload's "type" must agree; an unnamed event arrives as "message"
          // and is typed by that payload instead. Either way an unrecognized
          // name is ignored, not rejected.
          const auto typed_by_payload = event_name == "message";
          if (!typed_by_payload && !known_event(event_name)) {
            return {};
          }
          auto root = parse_payload(data, "Anthropic");
          if (!root) {
            return std::unexpected(std::move(root.error()));
          }
          const auto type_member = root->find("type");
          if (!type_member) {
            return err(ErrorCategory::protocol,
                       "Anthropic stream data at $.type is a required member");
          }
          const auto type = type_member->string();
          if (!type) {
            return err(ErrorCategory::protocol,
                       "Anthropic stream data at $.type must be a string");
          }
          if (typed_by_payload) {
            if (!known_event(*type)) {
              return {};
            }
          } else if (event_name != *type) {
            return err(ErrorCategory::protocol,
                       "Anthropic SSE event name and payload type do not match");
          }
          return decode_payload<AnthropicEvent>(*root, "Anthropic")
              .and_then([&](AnthropicEvent event) {
                EventContext context{
                    .root = *root, .state = state, .decode = *decode, .out = out};
                return std::visit(
                    [&context](auto& payload) { return handle(payload, context); },
                    event);
              });
        });
  }
};

} // namespace

std::unique_ptr<ProviderAdapter> make_anthropic_adapter() {
  return std::make_unique<AnthropicAdapter>();
}

std::unique_ptr<ProviderAdapter> make_provider_adapter(const ProviderDialect dialect) {
  switch (dialect) {
  case ProviderDialect::anthropic:
    return make_anthropic_adapter();
  case ProviderDialect::openai_compatible:
    return make_openai_adapter();
  }
  std::unreachable();
}

} // namespace scry::detail
