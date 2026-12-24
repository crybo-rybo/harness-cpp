#include "core/model.hpp"
#include "core/provider.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "provider/answer_schema.hpp"
#include "provider/shared.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <schemacpp/annotations.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp::detail {
namespace {

// ---------------------------------------------------------------------------
// Request wire types and encoding
// ---------------------------------------------------------------------------

struct[[= schemacpp::tag{"text"}]] AnthropicText {
  std::string_view text;
};

struct[[= schemacpp::tag{"tool_use"}]] AnthropicToolUse {
  std::string_view id;
  std::string_view name;
  const schemacpp::Json& input;
};

// `content` is text, which tool_result_content() takes from the result document, and
// `input` above is the document itself.
struct[[= schemacpp::tag{"tool_result"}]] AnthropicToolResult {
  std::string_view tool_use_id;
  std::string_view content;
  bool is_error;
};

struct[[= schemacpp::tag{"thinking"}]] AnthropicThinking {
  std::string_view thinking;
  std::string_view signature;
};

struct[[= schemacpp::tag{"redacted_thinking"}]] AnthropicRedactedThinking {
  std::string_view data;
};

using AnthropicBlock =
    std::variant<AnthropicText, AnthropicToolUse, AnthropicToolResult,
                 AnthropicThinking, AnthropicRedactedThinking>;

struct AnthropicMessage {
  Role role;
  std::vector<AnthropicBlock> content;
};

struct[[= schemacpp::skip_null]] AnthropicTool {
  std::string_view name;
  std::string_view description;
  const schemacpp::Json& input_schema;
  StrictFlag strict;
};

// `{"type":"none"}` disables further calls once a turn spends its call budget.
struct AnthropicToolChoice {
  schemacpp::literal<"none"> type{};
};

struct AnthropicOutputFormat {
  schemacpp::literal<"json_schema"> type{};
  const schemacpp::Json& schema;
};

// Constrains the text of a reply, not its tool calls.
struct AnthropicOutputConfig {
  AnthropicOutputFormat format;
};

// At the top level of a request, this caches everything up to its last block.
struct AnthropicCacheControl {
  schemacpp::literal<"ephemeral"> type{};
};

struct[[= schemacpp::skip_null]] AnthropicBody {
  std::string_view model;
  std::optional<AnthropicCacheControl> cache_control;
  std::optional<std::uint32_t> max_tokens;
  std::optional<std::string_view> system;
  std::vector<AnthropicMessage> messages;
  std::optional<std::vector<AnthropicTool>> tools;
  std::optional<AnthropicToolChoice> tool_choice;
  std::optional<AnthropicOutputConfig> output_config;
  std::optional<double> temperature;
  std::optional<double> top_p;
  schemacpp::literal<true> stream{};
};

[[nodiscard]] Result<AnthropicBlock> encode_content(const ContentBlock& block,
                                                    OwnedText& owned) {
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
  return tool_result_content(result.result, owned)
      .transform([&result](const std::string_view content) {
        return AnthropicBlock{AnthropicToolResult{
            .tool_use_id = result.tool_call_id,
            .content = content,
            .is_error = result.is_error,
        }};
      });
}

// Anthropic rejects a thinking block without a signature; compatible servers may omit
// it.
[[nodiscard]] std::optional<AnthropicBlock>
encode_thinking(const ThinkingBlock& block) {
  if (const auto* text = std::get_if<ThinkingText>(&block.value)) {
    if (text->signature.empty()) {
      return std::nullopt;
    }
    return AnthropicThinking{.thinking = text->thinking, .signature = text->signature};
  }
  return AnthropicRedactedThinking{.data =
                                       std::get<RedactedThinking>(block.value).data};
}

// The Messages API takes one message per role turn, so consecutive same-role
// messages are concatenated into a single content array rather than emitted as
// separate entries. Thinking goes back to where it stood, because Claude checks what
// came before each block.
[[nodiscard]] Status append_message(std::vector<AnthropicMessage>& encoded,
                                    OwnedText& owned, const Message& message,
                                    std::span<const ThinkingBlock> thinking) {
  if (encoded.empty() || encoded.back().role != message.role) {
    encoded.push_back(AnthropicMessage{.role = message.role, .content = {}});
  }
  auto& content = encoded.back().content;
  const auto append_thinking = [&](const std::size_t position) {
    for (; !thinking.empty() && thinking.front().position == position;
         thinking = thinking.subspan(1)) {
      if (auto wire = encode_thinking(thinking.front())) {
        content.push_back(std::move(*wire));
      }
    }
  };
  for (std::size_t index = 0; index < message.content.size(); ++index) {
    append_thinking(index);
    auto wire = encode_content(message.content[index], owned);
    if (!wire) {
      return std::unexpected(std::move(wire.error()));
    }
    content.push_back(std::move(*wire));
  }
  append_thinking(message.content.size());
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
            .strict = strict_flag(tool.strict),
        });
      });
}

[[nodiscard]] Result<std::string> make_request_body(const Config& config,
                                                    const ModelRequest& request) {
  OwnedText owned{};
  std::vector<AnthropicMessage> messages{};
  messages.reserve(request.message_count());
  if (request.history) {
    for (const auto& message : *request.history) {
      if (auto status = append_message(messages, owned, message, {}); !status) {
        return std::unexpected(std::move(status.error()));
      }
    }
  }
  std::size_t thinking_cursor = 0;
  for (std::size_t index = 0; index < request.messages.size(); ++index) {
    std::span<const ThinkingBlock> thinking{};
    while (thinking_cursor < request.thinking.size() &&
           request.thinking[thinking_cursor].message < index) {
      ++thinking_cursor;
    }
    if (thinking_cursor < request.thinking.size() &&
        request.thinking[thinking_cursor].message == index) {
      thinking = request.thinking[thinking_cursor].blocks;
      ++thinking_cursor;
    }
    if (auto status =
            append_message(messages, owned, request.messages[index], thinking);
        !status) {
      return std::unexpected(std::move(status.error()));
    }
  }

  if (request.answer_format) {
    if (auto status =
            embedded_object_root(request.answer_format->wire_schema.text,
                                 "Anthropic answer schema must be a JSON object");
        !status) {
      return std::unexpected(std::move(status.error()));
    }
  }

  return encode_tools<AnthropicTool>(request, append_tool)
      .and_then([&](std::optional<std::vector<AnthropicTool>> tools) {
        const auto disable_tools = tools.has_value() && request.disable_tools;
        const auto& sampling = request.sampling;
        const AnthropicBody body{
            .model = request.model,
            .cache_control = config.prompt_caching
                                 ? std::optional{AnthropicCacheControl{}}
                                 : std::nullopt,
            .max_tokens = sampling.max_tokens,
            .system = request.system_prompt.empty()
                          ? std::nullopt
                          : std::optional<std::string_view>{request.system_prompt},
            .messages = std::move(messages),
            .tools = std::move(tools),
            .tool_choice =
                disable_tools ? std::optional{AnthropicToolChoice{}} : std::nullopt,
            .output_config =
                request.answer_format
                    ? std::optional{AnthropicOutputConfig{
                          .format = {.schema = request.answer_format->wire_schema}}}
                    : std::nullopt,
            .temperature = sampling.temperature,
            .top_p = sampling.top_p,
        };
        return encode_request_body(body, "Anthropic");
      });
}

// ---------------------------------------------------------------------------
// Stream wire types and decoding
// ---------------------------------------------------------------------------

struct[[ = schemacpp::tag{"text"}, = schemacpp::ignore_unknown ]] AnthropicTextContent {
  std::string text;
};

struct[[ = schemacpp::tag{"tool_use"}, = schemacpp::ignore_unknown ]]
    AnthropicToolUseContent {
  std::string id;
  std::string name;
  schemacpp::JsonObject input;
};

struct[[ = schemacpp::tag{"thinking"}, = schemacpp::ignore_unknown ]]
    AnthropicThinkingContent {
  std::string thinking;
  // Claude always signs its thinking. A compatible server may not.
  std::string signature{};
};

struct[[ = schemacpp::tag{"redacted_thinking"}, = schemacpp::ignore_unknown ]]
    AnthropicRedactedThinkingContent {
  std::string data;
};

using AnthropicContent =
    std::variant<AnthropicTextContent, AnthropicToolUseContent,
                 AnthropicThinkingContent, AnthropicRedactedThinkingContent>;

// `input_tokens` leaves out what the two cache counts report.
struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] AnthropicUsage {
  std::optional<std::uint64_t> input_tokens;
  std::optional<std::uint64_t> cache_read_input_tokens;
  std::optional<std::uint64_t> cache_creation_input_tokens;
  std::optional<std::uint64_t> output_tokens;
};

enum class AnthropicMessageType : std::uint8_t { message };

// Why a response was refused or stopped. The API documents both members as optional
// and the object as informational, so it is read best-effort.
struct[[
  = schemacpp::ignore_unknown, = schemacpp::skip_null, = schemacpp::default_on_error
]] AnthropicStopDetails {
  std::optional<std::string> category;
  std::optional<std::string> explanation;
};

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]]
    AnthropicResponseMessage {
  AnthropicMessageType type;
  std::vector<AnthropicContent> content;
  std::optional<std::string> stop_reason;
  [[= schemacpp::default_on_error]] std::optional<AnthropicStopDetails> stop_details;
  AnthropicUsage usage{};
  // A diagnostic, read best-effort: one of the wrong kind reads as absent.
  [[= schemacpp::default_on_error]] std::optional<std::string> request_id;
};

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]]
    AnthropicMessageDeltaBody {
  std::optional<std::string> stop_reason;
  [[= schemacpp::default_on_error]] std::optional<AnthropicStopDetails> stop_details;
};

struct[[ = schemacpp::tag{"text_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicTextDelta {
  std::string text;
};

struct[[ = schemacpp::tag{"input_json_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicInputJsonDelta {
  std::string partial_json;
};

struct[[ = schemacpp::tag{"thinking_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicThinkingDelta {
  std::string thinking;
};

struct[[ = schemacpp::tag{"signature_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicSignatureDelta {
  std::string signature;
};

using AnthropicDelta = std::variant<AnthropicTextDelta, AnthropicInputJsonDelta,
                                    AnthropicThinkingDelta, AnthropicSignatureDelta>;

struct[[ = schemacpp::tag{"message_start"}, = schemacpp::ignore_unknown ]]
    AnthropicMessageStart {
  AnthropicResponseMessage message;
};

struct[[ = schemacpp::tag{"content_block_start"}, = schemacpp::ignore_unknown ]]
    AnthropicContentBlockStart {
  std::size_t index;
  AnthropicContent content_block;
};

struct[[ = schemacpp::tag{"content_block_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicContentBlockDelta {
  std::size_t index;
  AnthropicDelta delta;
};

struct[[ = schemacpp::tag{"content_block_stop"}, = schemacpp::ignore_unknown ]]
    AnthropicContentBlockStop {
  std::size_t index;
};

struct[[ = schemacpp::tag{"message_delta"}, = schemacpp::ignore_unknown ]]
    AnthropicMessageDelta {
  AnthropicMessageDeltaBody delta;
  AnthropicUsage usage{};
};

struct[[ = schemacpp::tag{"message_stop"}, = schemacpp::ignore_unknown ]]
    AnthropicMessageStop {};

// Only the error's identifiers are read here, each best-effort. The provider's
// message comes in several shapes, so transport_policy::provider_message reads it.
struct[[
  = schemacpp::tag{"error"}, = schemacpp::ignore_unknown, = schemacpp::skip_null,
  = schemacpp::default_on_error
]] AnthropicErrorEvent {
  std::optional<ProviderErrorBody> error;
  std::optional<std::string> request_id;
};

struct[[ = schemacpp::tag{"ping"}, = schemacpp::ignore_unknown ]] AnthropicPing {};

using AnthropicEvent =
    std::variant<AnthropicMessageStart, AnthropicContentBlockStart,
                 AnthropicContentBlockDelta, AnthropicContentBlockStop,
                 AnthropicMessageDelta, AnthropicMessageStop, AnthropicErrorEvent,
                 AnthropicPing>;

[[nodiscard]] FinishReason
decode_anthropic_finish(const std::optional<std::string_view> reason) {
  if (!reason) {
    return FinishReason::unknown;
  }
  if (*reason == "end_turn" || *reason == "stop_sequence") {
    return FinishReason::completed;
  }
  if (*reason == "max_tokens" || *reason == "model_context_window_exceeded") {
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
[[nodiscard]] Status apply_anthropic_usage(const AnthropicUsage& reported,
                                           Usage& usage) {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  const auto uncached = reported.input_tokens.value_or(
      usage.input_tokens - usage.cached_input_tokens - usage.cache_write_input_tokens);
  const auto read =
      reported.cache_read_input_tokens.value_or(usage.cached_input_tokens);
  const auto written =
      reported.cache_creation_input_tokens.value_or(usage.cache_write_input_tokens);
  if (read > maximum - uncached || written > maximum - uncached - read) {
    return err(ErrorCategory::protocol, "Anthropic input usage counters overflow");
  }
  usage = {
      .input_tokens = uncached + read + written,
      .output_tokens = reported.output_tokens.value_or(usage.output_tokens),
      .cached_input_tokens = read,
      .cache_write_input_tokens = written,
  };
  return {};
}

[[nodiscard]] bool known_event(const std::string_view name) noexcept {
  return std::ranges::contains(schemacpp::tags_v<AnthropicEvent>, name);
}

struct EventContext {
  ProviderDecodeState& state;
  AnthropicProviderDecodeState& decode;
  std::vector<ProviderEvent>& out;
  const schemacpp::JsonView& payload;
};

// Appends a decoded block to the response, publishing any text it starts with.
void push_block(AnthropicTextContent& content, bool, EventContext& context) {
  if (!content.text.empty()) {
    context.out.push_back(ProviderTextDelta{.text = content.text});
  }
  context.state.response.content.emplace_back(
      TextBlock{.text = std::move(content.text)});
  context.state.semantic_output_consumed = true;
}

void push_block(AnthropicToolUseContent& content, const bool streaming_start,
                EventContext& context) {
  // Deltas supply the entire input. Only initial message content carries
  // complete arguments, whose original spelling must reach duplicate detection.
  context.state.response.content.emplace_back(ToolCallBlock{
      .id = std::move(content.id),
      .name = std::move(content.name),
      .arguments = {.text = streaming_start ? std::string{}
                                            : std::move(content.input.text)},
  });
  context.state.semantic_output_consumed = true;
}

// The host never sees thinking, so it consumes no semantic output and a failed attempt
// can still be retried.
void push_block(AnthropicThinkingContent& content, bool, EventContext& context) {
  auto& response = context.state.response;
  response.thinking.push_back({
      .position = response.content.size(),
      .value = ThinkingText{.thinking = std::move(content.thinking),
                            .signature = std::move(content.signature)},
  });
}

void push_block(AnthropicRedactedThinkingContent& content, bool,
                EventContext& context) {
  auto& response = context.state.response;
  response.thinking.push_back({
      .position = response.content.size(),
      .value = RedactedThinking{.data = std::move(content.data)},
  });
}

[[nodiscard]] std::size_t block_count(const ModelResponse& response) noexcept {
  return response.content.size() + response.thinking.size();
}

// The last block to begin when it is thinking, or null when it is content.
[[nodiscard]] ThinkingBlock* last_thinking(ModelResponse& response) noexcept {
  if (response.thinking.empty() ||
      response.thinking.back().position != response.content.size()) {
    return nullptr;
  }
  return &response.thinking.back();
}

// `stop_details` may accompany any stop reason; refusal and schema enforcement read it.
void apply_refusal_details(AnthropicStopDetails& details, ModelRefusal& refusal) {
  refusal.message = std::move(details.explanation).value_or("");
  if (const auto category =
          details.category ? sanitize_error_token(*details.category) : std::nullopt) {
    refusal.detail = "anthropic:" + *category;
  }
}

void apply_stop_reason(const std::optional<std::string>& reason,
                       std::optional<AnthropicStopDetails>& details,
                       EventContext& context) {
  context.state.response.finish_reason = decode_anthropic_finish(reason);
  context.decode.finish_observed = reason.has_value();
  context.state.response.context_window_exceeded =
      reason == "model_context_window_exceeded";
  if (reason == "refusal") {
    auto& refusal = context.state.response.refusal.emplace();
    context.state.semantic_output_consumed = true;
    if (details) {
      apply_refusal_details(*details, refusal);
    }
  }
  if (reason == "schema_enforcement_failed") {
    context.state.response.schema_enforcement_failed = true;
    if (details && details->explanation) {
      context.state.response.schema_enforcement_message =
          std::move(*details->explanation);
    }
  }
}

[[nodiscard]] Status handle(AnthropicMessageStart& event, EventContext& context) {
  if (context.decode.message_started) {
    return err(ErrorCategory::protocol,
               "Anthropic stream emitted more than one message_start");
  }
  auto& message = event.message;
  if (context.state.response.provider_request_id.empty()) {
    context.state.response.provider_request_id = message.request_id.value_or("");
  }
  if (auto status = apply_anthropic_usage(message.usage, context.state.response.usage);
      !status) {
    return status;
  }
  apply_stop_reason(message.stop_reason, message.stop_details, context);
  context.decode.message_started = true;
  for (auto& content : message.content) {
    std::visit([&](auto& block) { push_block(block, false, context); }, content);
  }
  return {};
}

[[nodiscard]] Status handle(AnthropicContentBlockStart& event, EventContext& context) {
  if (!context.decode.message_started || context.decode.active_content_index ||
      context.decode.finish_observed) {
    return err(ErrorCategory::protocol,
               "Anthropic content block began outside the message lifecycle");
  }
  if (event.index != block_count(context.state.response)) {
    return err(ErrorCategory::protocol,
               "Anthropic content blocks did not begin in contiguous order");
  }
  std::visit([&](auto& block) { push_block(block, true, context); },
             event.content_block);
  context.decode.active_content_index = event.index;
  return {};
}

// The active block, or null when it is thinking. The active block is always the
// last to begin, so a response block is the last one.
[[nodiscard]] Result<ContentBlock*> indexed_block(const std::size_t index,
                                                  EventContext& context) {
  if (index >= block_count(context.state.response)) {
    return err(ErrorCategory::protocol,
               "Anthropic content event referenced an unknown block");
  }
  if (context.decode.active_content_index != index) {
    return err(ErrorCategory::protocol,
               "Anthropic content event targeted a block that is not active");
  }
  if (last_thinking(context.state.response) != nullptr) {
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

[[nodiscard]] Result<ThinkingText*> active_thinking(EventContext& context) {
  auto* block = last_thinking(context.state.response);
  auto* text = block == nullptr ? nullptr : std::get_if<ThinkingText>(&block->value);
  if (text == nullptr) {
    return err(ErrorCategory::protocol,
               "Anthropic thinking delta targeted a non-thinking block");
  }
  return text;
}

[[nodiscard]] Status apply_delta(const AnthropicThinkingDelta& delta, ContentBlock*,
                                 EventContext& context) {
  return active_thinking(context).transform(
      [&delta](ThinkingText* block) { block->thinking.append(delta.thinking); });
}

[[nodiscard]] Status apply_delta(const AnthropicSignatureDelta& delta, ContentBlock*,
                                 EventContext& context) {
  return active_thinking(context).transform(
      [&delta](ThinkingText* block) { block->signature.append(delta.signature); });
}

[[nodiscard]] Status handle(AnthropicContentBlockDelta& event, EventContext& context) {
  return indexed_block(event.index, context).and_then([&](ContentBlock* block) {
    return std::visit([&](auto& delta) { return apply_delta(delta, block, context); },
                      event.delta);
  });
}

[[nodiscard]] Status handle(const AnthropicContentBlockStop& event,
                            EventContext& context) {
  return indexed_block(event.index, context).transform([&](ContentBlock*) {
    context.decode.active_content_index.reset();
  });
}

// Whether the response stopped where it was, which can leave its last block without a
// content_block_stop. The turn machine sends no thinking or tool call of such a
// response back.
[[nodiscard]] bool stopped_early(const std::optional<std::string>& reason) noexcept {
  return reason == "max_tokens" || reason == "model_context_window_exceeded" ||
         reason == "refusal" || reason == "schema_enforcement_failed";
}

[[nodiscard]] Status handle(AnthropicMessageDelta& event, EventContext& context) {
  if (stopped_early(event.delta.stop_reason)) {
    context.decode.active_content_index.reset();
  }
  if (!context.decode.message_started || context.decode.active_content_index ||
      context.decode.finish_observed) {
    return err(ErrorCategory::protocol,
               "Anthropic message_delta violated the message lifecycle");
  }
  apply_stop_reason(event.delta.stop_reason, event.delta.stop_details, context);
  return apply_anthropic_usage(event.usage, context.state.response.usage);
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

[[nodiscard]] Status handle(AnthropicErrorEvent& event, EventContext& context) {
  const auto type = error_type(event.error).value_or("unknown_error");
  Error error =
      provider_error(error_category(type), "Anthropic stream returned an error",
                     "anthropic:" + type, context.payload);
  error.provider_request_id = std::move(event.request_id).value_or("");
  return std::unexpected(std::move(error));
}

[[nodiscard]] Status handle(const AnthropicPing&, EventContext&) { return {}; }

class AnthropicAdapter final : public ProviderAdapter {
public:
  [[nodiscard]] Result<AnswerFormat> answer_format(const schemacpp::Json& schema,
                                                   const bool strict) const override {
    return (strict ? Result<schemacpp::Json>{schema} : claude_answer_schema(schema))
        .transform([&schema](schemacpp::Json wire_schema) {
          return AnswerFormat{
              .schema = schema,
              .wire_schema = std::move(wire_schema),
              .beside_tools = true,
          };
        });
  }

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
                    .state = state, .decode = *decode, .out = out, .payload = *root};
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

} // namespace harnesscpp::detail
