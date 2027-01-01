#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>

/// @file
/// Builders for the provider response bodies a ScriptedServer sends.
///
/// These produce the exact server-sent-event bytes each dialect's decoder
/// accepts, so a downstream test can describe a turn by what the model said
/// rather than by transcribing wire frames. Every string they embed is encoded
/// as a JSON string literal, so assistant text with newlines, quotes, or tabs
/// and a pretty-printed tool-argument document all survive the round trip.
/// Every builder returns a complete response body; hand it to
/// ScriptedResponse::body_chunks whole, or split it at any byte to prove a
/// decoder reassembles frames it did not receive intact.
///
/// The error-body builders are the non-2xx counterpart: pair one with a
/// ScriptedResponse::status the provider would have returned with it, because
/// harness-cpp classifies the response by that status rather than decoding the body as
/// a stream.
namespace harnesscpp::testing {

/// One tool call announced by a scripted stream.
///
/// `arguments` is the tool input as plain JSON; the builders encode it into the
/// dialect's wire form, and an empty value announces the call without streaming
/// any input.
struct ToolUseBlock {
  /// Provider-assigned call identifier echoed back with the tool result.
  std::string_view id{};
  /// Registered tool name the call dispatches to.
  std::string_view name{};
  /// Tool input as plain JSON.
  std::string_view arguments{};
};

// Frame pieces shared by the builders below. Not part of the API. The name
// avoids `detail` so it cannot shadow harnesscpp::detail inside harnesscpp::testing.
namespace stream_frames {

[[nodiscard]] inline std::string
anthropic_message_start(const std::string_view message_id,
                        const std::string_view request_id,
                        const std::uint32_t input_tokens) {
  const auto req = request_id.empty()
                       ? std::string{}
                       : std::format(R"(,"request_id":{})",
                                     schemacpp::escape_json_string(request_id));
  return std::format(
      "event: message_start\n"
      R"(data: {{"type":"message_start","message":{{"id":{}{},"type":"message",)"
      R"("role":"assistant","content":[],"model":"test-model","stop_reason":null,)"
      R"("usage":{{"input_tokens":{},"output_tokens":0}}}}}})"
      "\n\n",
      schemacpp::escape_json_string(message_id), req, input_tokens);
}

[[nodiscard]] inline std::string
anthropic_message_end(const std::string_view stop_reason,
                      const std::size_t output_tokens) {
  return std::format(
      "event: message_delta\n"
      R"(data: {{"type":"message_delta","delta":{{"stop_reason":{}}},"usage":{{"output_tokens":{}}}}})"
      "\n\n"
      "event: message_stop\n"
      R"(data: {{"type":"message_stop"}})"
      "\n\n",
      schemacpp::escape_json_string(stop_reason), output_tokens);
}

[[nodiscard]] inline std::string anthropic_text_block(const std::size_t index,
                                                      const std::string_view text) {
  return std::format(
      "event: content_block_start\n"
      R"(data: {{"type":"content_block_start","index":{0},"content_block":{{"type":"text","text":""}}}})"
      "\n\n"
      "event: content_block_delta\n"
      R"(data: {{"type":"content_block_delta","index":{0},"delta":{{"type":"text_delta","text":{1}}}}})"
      "\n\n"
      "event: content_block_stop\n"
      R"(data: {{"type":"content_block_stop","index":{0}}})"
      "\n\n",
      index, schemacpp::escape_json_string(text));
}

[[nodiscard]] inline std::string
anthropic_tool_blocks(std::size_t start_index,
                      const std::initializer_list<ToolUseBlock> blocks) {
  std::string events;
  for (const auto& block : blocks) {
    const auto delta =
        block.arguments.empty()
            ? std::string{}
            : std::format(
                  "event: content_block_delta\n"
                  R"(data: {{"type":"content_block_delta","index":{},"delta":{{"type":"input_json_delta","partial_json":{}}}}})"
                  "\n\n",
                  start_index, schemacpp::escape_json_string(block.arguments));
    events += std::format(
        "event: content_block_start\n"
        R"(data: {{"type":"content_block_start","index":{0},"content_block":{{"type":"tool_use","id":{1},"name":{2},"input":{{}}}}}})"
        "\n\n"
        "{3}"
        "event: content_block_stop\n"
        R"(data: {{"type":"content_block_stop","index":{0}}})"
        "\n\n",
        start_index, schemacpp::escape_json_string(block.id),
        schemacpp::escape_json_string(block.name), delta);
    ++start_index;
  }
  return events;
}

// Everything each OpenAI-compatible chunk repeats before its choices array.
[[nodiscard]] inline std::string openai_chunk_prefix(const std::string_view id) {
  return std::format(R"(data: {{"id":{},"object":"chat.completion.chunk","choices":)",
                     schemacpp::escape_json_string(id));
}

// The finish chunk, the usage chunk, and the terminating sentinel.
[[nodiscard]] inline std::string
openai_stream_end(const std::string_view prefix, const std::string_view finish_reason,
                  const std::uint32_t prompt_tokens,
                  const std::uint32_t completion_tokens) {
  return std::format(
      R"({0}[{{"index":0,"delta":{{}},"finish_reason":{1}}}]}})"
      "\n\n"
      R"({0}[],"usage":{{"prompt_tokens":{2},"completion_tokens":{3},"total_tokens":{4}}}}})"
      "\n\n"
      "data: [DONE]\n\n",
      prefix, schemacpp::escape_json_string(finish_reason), prompt_tokens,
      completion_tokens, prompt_tokens + completion_tokens);
}

[[nodiscard]] inline std::string
openai_tool_calls_json(const std::initializer_list<ToolUseBlock> blocks) {
  std::string json;
  std::size_t index = 0;
  for (const auto& block : blocks) {
    if (index != 0) {
      json += ',';
    }
    json += std::format(
        R"({{"index":{},"id":{},"type":"function","function":{{"name":{},"arguments":{}}}}})",
        index, schemacpp::escape_json_string(block.id),
        schemacpp::escape_json_string(block.name),
        schemacpp::escape_json_string(block.arguments));
    ++index;
  }
  return json;
}

} // namespace stream_frames

/// Builds the canonical six-event Anthropic text completion.
///
/// A typed turn's answer is such a text: pass the JSON object as `text`.
/// @param text Assistant text delivered as one content delta.
/// @param message_id Provider message identifier.
/// @param request_id Correlation identifier carried in message_start; omitted
/// when empty.
/// @param input_tokens Prompt tokens reported by message_start.
/// @param output_tokens Completion tokens reported by message_delta.
/// @param stop_reason Anthropic stop reason reported by message_delta, such as
/// `max_tokens` for a reply cut short or `refusal`.
/// @return A complete Anthropic response body.
[[nodiscard]] inline std::string anthropic_text_stream(
    const std::string_view text, const std::string_view message_id = "msg_test",
    const std::string_view request_id = {}, const std::uint32_t input_tokens = 2,
    const std::uint32_t output_tokens = 2,
    const std::string_view stop_reason = "end_turn") {
  return stream_frames::anthropic_message_start(message_id, request_id, input_tokens) +
         stream_frames::anthropic_text_block(0, text) +
         stream_frames::anthropic_message_end(stop_reason, output_tokens);
}

/// Builds an Anthropic stream whose content is one or more tool_use blocks.
///
/// The stop reason is a parameter because a stream that announces tool calls
/// and then ends the turn anyway is itself a case worth scripting. Reported
/// output tokens are the block count.
/// @param blocks Calls the assistant announces, in content-block order.
/// @param message_id Provider message identifier.
/// @param stop_reason Anthropic stop reason reported by message_delta.
/// @param input_tokens Prompt tokens reported by message_start.
/// @return A complete Anthropic response body.
[[nodiscard]] inline std::string
anthropic_tool_stream(const std::initializer_list<ToolUseBlock> blocks,
                      const std::string_view message_id = "msg_tools",
                      const std::string_view stop_reason = "tool_use",
                      const std::uint32_t input_tokens = 3) {
  return stream_frames::anthropic_message_start(message_id, {}, input_tokens) +
         stream_frames::anthropic_tool_blocks(0, blocks) +
         stream_frames::anthropic_message_end(stop_reason, blocks.size());
}

/// Builds an Anthropic stream whose content is a text block followed by one or
/// more tool_use blocks.
///
/// Reported output tokens are the block count, the text block included.
/// @param text Assistant text delivered as one content delta before the calls.
/// @param blocks Calls the assistant announces after the text, in order.
/// @param message_id Provider message identifier.
/// @param stop_reason Anthropic stop reason reported by message_delta.
/// @param input_tokens Prompt tokens reported by message_start.
/// @return A complete Anthropic response body.
[[nodiscard]] inline std::string
anthropic_text_tool_stream(const std::string_view text,
                           const std::initializer_list<ToolUseBlock> blocks,
                           const std::string_view message_id = "msg_text_tools",
                           const std::string_view stop_reason = "tool_use",
                           const std::uint32_t input_tokens = 3) {
  return stream_frames::anthropic_message_start(message_id, {}, input_tokens) +
         stream_frames::anthropic_text_block(0, text) +
         stream_frames::anthropic_tool_blocks(1, blocks) +
         stream_frames::anthropic_message_end(stop_reason, 1 + blocks.size());
}

/// Builds the canonical OpenAI-compatible text completion.
///
/// A role chunk, one content delta, a finish chunk, a usage chunk, then the
/// terminating sentinel. An empty `text` still emits the content delta, because
/// a compatible server streaming nothing is itself a case worth scripting. A typed
/// turn's answer is such a text: pass the JSON object as `text`.
/// @param text Assistant text delivered as one content delta.
/// @param completion_id Chat-completion identifier repeated by every chunk.
/// @param prompt_tokens Prompt tokens reported by the usage chunk.
/// @param completion_tokens Completion tokens reported by the usage chunk.
/// @param finish_reason OpenAI finish reason reported by the finish chunk, such as
/// `length` for a reply cut short or `content_filter`.
/// @return A complete OpenAI-compatible response body.
[[nodiscard]] inline std::string openai_text_stream(
    const std::string_view text, const std::string_view completion_id = "chatcmpl-test",
    const std::uint32_t prompt_tokens = 4, const std::uint32_t completion_tokens = 2,
    const std::string_view finish_reason = "stop") {
  const auto prefix = stream_frames::openai_chunk_prefix(completion_id);
  return std::format(
      R"({0}[{{"index":0,"delta":{{"role":"assistant"}},"finish_reason":null}}]}})"
      "\n\n"
      R"({0}[{{"index":0,"delta":{{"content":{1}}},"finish_reason":null}}]}})"
      "\n\n{2}",
      prefix, schemacpp::escape_json_string(text),
      stream_frames::openai_stream_end(prefix, finish_reason, prompt_tokens,
                                       completion_tokens));
}

/// Builds an OpenAI-compatible stream that announces one or more tool calls.
///
/// Every call arrives complete in the first chunk and the turn finishes with
/// `tool_calls`, which is the shape a compatible server produces once its
/// arguments have been fully generated. Splitting the returned body across
/// chunks still exercises the decoder's reassembly.
/// @param blocks Calls the assistant announces, in tool_calls order.
/// @param completion_id Chat-completion identifier repeated by every chunk.
/// @param prompt_tokens Prompt tokens reported by the usage chunk.
/// @param completion_tokens Completion tokens reported by the usage chunk.
/// @return A complete OpenAI-compatible response body.
[[nodiscard]] inline std::string
openai_tool_stream(const std::initializer_list<ToolUseBlock> blocks,
                   const std::string_view completion_id = "chatcmpl-tools",
                   const std::uint32_t prompt_tokens = 4,
                   const std::uint32_t completion_tokens = 3) {
  const auto prefix = stream_frames::openai_chunk_prefix(completion_id);
  return std::format(
      R"({0}[{{"index":0,"delta":{{"role":"assistant","tool_calls":[{1}]}},"finish_reason":null}}]}})"
      "\n\n{2}",
      prefix, stream_frames::openai_tool_calls_json(blocks),
      stream_frames::openai_stream_end(prefix, "tool_calls", prompt_tokens,
                                       completion_tokens));
}

/// Builds an OpenAI-compatible stream that delivers text and then announces one
/// or more tool calls.
///
/// The finish reason is a parameter because a stream cut short or filtered
/// mid-call is itself a case worth scripting.
/// @param text Assistant text delivered as one content delta before the calls.
/// @param blocks Calls the assistant announces, in tool_calls order.
/// @param completion_id Chat-completion identifier repeated by every chunk.
/// @param finish_reason OpenAI finish reason reported by the finish chunk.
/// @param prompt_tokens Prompt tokens reported by the usage chunk.
/// @param completion_tokens Completion tokens reported by the usage chunk.
/// @return A complete OpenAI-compatible response body.
[[nodiscard]] inline std::string openai_text_tool_stream(
    const std::string_view text, const std::initializer_list<ToolUseBlock> blocks,
    const std::string_view completion_id = "chatcmpl-text-tools",
    const std::string_view finish_reason = "tool_calls",
    const std::uint32_t prompt_tokens = 4, const std::uint32_t completion_tokens = 3) {
  const auto prefix = stream_frames::openai_chunk_prefix(completion_id);
  return std::format(
      R"({0}[{{"index":0,"delta":{{"role":"assistant","content":{1}}},"finish_reason":null}}]}})"
      "\n\n"
      R"({0}[{{"index":0,"delta":{{"tool_calls":[{2}]}},"finish_reason":null}}]}})"
      "\n\n{3}",
      prefix, schemacpp::escape_json_string(text),
      stream_frames::openai_tool_calls_json(blocks),
      stream_frames::openai_stream_end(prefix, finish_reason, prompt_tokens,
                                       completion_tokens));
}

/// Builds the JSON body an OpenAI-compatible server returns with a non-2xx
/// status.
///
/// This is a plain HTTP error body, not a stream: pair it with
/// `ScriptedResponse::status`, which decides the error's category and whether
/// the runtime retries. The body supplies the sanitized `openai:<type>` token the
/// error carries as its provider_detail, and `scripted error` as its
/// provider_message.
/// @param status HTTP status the server reported, echoed as the numeric code.
/// @param type Provider error type, for example `rate_limit_exceeded`.
/// @return A complete OpenAI-compatible error body.
[[nodiscard]] inline std::string openai_error_body(const int status,
                                                   const std::string_view type) {
  return std::format(
      R"({{"error":{{"message":"scripted error","type":{},"code":{}}}}})",
      schemacpp::escape_json_string(type), status);
}

/// Builds the JSON body Anthropic returns with a non-2xx status.
///
/// The Anthropic counterpart of openai_error_body: pair it with
/// `ScriptedResponse::status`, which decides the error's category and whether
/// the runtime retries, while the body supplies the sanitized
/// `anthropic:<type>` provider_detail token and `scripted error` as the
/// provider_message.
/// @param type Provider error type, for example `rate_limit_error`.
/// @return A complete Anthropic error body.
[[nodiscard]] inline std::string anthropic_error_body(const std::string_view type) {
  return std::format(
      R"({{"type":"error","error":{{"type":{},"message":"scripted error"}}}})",
      schemacpp::escape_json_string(type));
}

} // namespace harnesscpp::testing
