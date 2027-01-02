#pragma once

#include <cstddef>
#include <format>
#include <initializer_list>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>

namespace test_support {

struct ToolUseBlock {
  std::string_view id;
  std::string_view name;
  std::string_view arguments;
};

inline std::string anthropic_event(std::string_view json) {
  return std::format("data: {}\n\n", json);
}

inline std::string anthropic_block(std::size_t index, std::string_view content,
                                   std::initializer_list<std::string_view> deltas) {
  std::string out = anthropic_event(
      std::format(R"({{"type":"content_block_start","index":{},"content_block":{}}})",
                  index, content));
  for (const auto delta : deltas) {
    out += anthropic_event(std::format(
        R"({{"type":"content_block_delta","index":{},"delta":{}}})", index, delta));
  }
  return out + anthropic_event(
                   std::format(R"({{"type":"content_block_stop","index":{}}})", index));
}

inline std::string
anthropic_text_stream(std::string_view text, std::string_view request_id = {},
                      std::string_view stop_reason = "end_turn",
                      std::initializer_list<ToolUseBlock> calls = {}) {
  using schemacpp::escape_json_string;
  const auto req = request_id.empty() ? std::string{}
                                      : std::format(R"(,"request_id":{})",
                                                    escape_json_string(request_id));
  auto stream = anthropic_event(std::format(
      R"({{"type":"message_start","message":{{"id":"msg_test"{},"type":"message",)"
      R"("role":"assistant","content":[],"model":"test-model","stop_reason":null,)"
      R"("usage":{{"input_tokens":2,"output_tokens":0}}}}}})",
      req));
  std::size_t index = 0;
  if (!text.empty() || calls.size() == 0) {
    stream += anthropic_block(index++, R"({"type":"text","text":""})",
                              {std::format(R"({{"type":"text_delta","text":{}}})",
                                           escape_json_string(text))});
  }
  for (const auto& call : calls) {
    stream += anthropic_block(
        index++,
        std::format(R"({{"type":"tool_use","id":{},"name":{},"input":{{}}}})",
                    escape_json_string(call.id), escape_json_string(call.name)),
        {std::format(R"({{"type":"input_json_delta","partial_json":{}}})",
                     escape_json_string(call.arguments))});
  }
  stream += anthropic_event(std::format(
      R"({{"type":"message_delta","delta":{{"stop_reason":{}}},"usage":{{"output_tokens":2}}}})",
      escape_json_string(stop_reason)));
  return stream + anthropic_event(R"({"type":"message_stop"})");
}

inline std::string anthropic_tool_stream(std::initializer_list<ToolUseBlock> calls,
                                         std::string_view stop_reason = "tool_use",
                                         std::string_view text = {}) {
  return anthropic_text_stream(text, {}, stop_reason, calls);
}

inline std::string openai_text_stream(std::string_view text,
                                      std::string_view finish_reason = "stop",
                                      int prompt_tokens = 4, int completion_tokens = 2,
                                      std::initializer_list<ToolUseBlock> calls = {}) {
  using schemacpp::escape_json_string;
  constexpr std::string_view prefix =
      R"(data: {"id":"chatcmpl-test","object":"chat.completion.chunk","choices":)";
  auto stream = std::format(
      R"({}[{{"index":0,"delta":{{"role":"assistant"}},"finish_reason":null}}]}})"
      "\n\n",
      prefix);
  if (!text.empty() || calls.size() == 0) {
    stream += std::format(
        R"({}[{{"index":0,"delta":{{"content":{}}},"finish_reason":null}}]}})"
        "\n\n",
        prefix, escape_json_string(text));
  }
  if (calls.size() != 0) {
    std::string json;
    std::size_t index = 0;
    for (const auto& call : calls) {
      if (index != 0) {
        json += ',';
      }
      json += std::format(
          R"({{"index":{},"id":{},"type":"function","function":{{"name":{},"arguments":{}}}}})",
          index++, escape_json_string(call.id), escape_json_string(call.name),
          escape_json_string(call.arguments));
    }
    stream += std::format(
        R"({}[{{"index":0,"delta":{{"tool_calls":[{}]}},"finish_reason":null}}]}})"
        "\n\n",
        prefix, json);
  }
  return stream +
         std::format(
             R"({0}[{{"index":0,"delta":{{}},"finish_reason":{1}}}]}})"
             "\n\n"
             R"({0}[],"usage":{{"prompt_tokens":{2},"completion_tokens":{3},"total_tokens":{4}}}}})"
             "\n\n"
             "data: [DONE]\n\n",
             prefix, escape_json_string(finish_reason), prompt_tokens,
             completion_tokens, prompt_tokens + completion_tokens);
}

inline std::string openai_tool_stream(std::initializer_list<ToolUseBlock> calls,
                                      std::string_view finish_reason = "tool_calls",
                                      std::string_view text = {}) {
  return openai_text_stream(text, finish_reason, 4, 3, calls);
}

} // namespace test_support
