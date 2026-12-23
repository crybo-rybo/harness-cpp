#include "core/model.hpp"
#include "core/provider.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "provider/answer_schema.hpp"
#include "provider/shared.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <optional>
#include <schemacpp/annotations.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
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

// `arguments` is a JSON string holding the argument document, not the document
// itself, which is why it is a string_view and `parameters` below is a Json.
struct OpenAiCallFunction {
  std::string_view name;
  std::string_view arguments;
};

struct OpenAiToolCall {
  std::string_view id;
  schemacpp::literal<"function"> type{};
  OpenAiCallFunction function;
};

// An assistant message with tool calls and no text sends `"content": null`, a
// distinct wire value from an omitted member, so `content` keeps its null while
// the class omits the others when they are disengaged.
struct[[= schemacpp::skip_null]] OpenAiMessage {
  std::string_view role;
  [[= schemacpp::emit_null]] std::optional<std::string_view> content;
  std::optional<std::string_view> tool_call_id;
  std::optional<std::vector<OpenAiToolCall>> tool_calls;
};

struct[[= schemacpp::skip_null]] OpenAiToolFunction {
  std::string_view name;
  std::string_view description;
  const schemacpp::Json& parameters;
  StrictFlag strict;
};

struct OpenAiTool {
  schemacpp::literal<"function"> type{};
  OpenAiToolFunction function;
};

struct OpenAiStreamOptions {
  schemacpp::literal<true> include_usage{};
};

struct[[= schemacpp::skip_null]] OpenAiJsonSchema {
  std::string_view name;
  std::optional<std::string_view> description;
  const schemacpp::Json& schema;
  StrictFlag strict;
};

struct OpenAiResponseFormat {
  schemacpp::literal<"json_schema"> type{};
  OpenAiJsonSchema json_schema;
};

struct[[= schemacpp::skip_null]] OpenAiBody {
  std::string_view model;
  std::vector<OpenAiMessage> messages;
  std::optional<std::vector<OpenAiTool>> tools;
  // Disables further calls once a turn spends its call budget.
  std::optional<schemacpp::literal<"none">> tool_choice;
  std::optional<OpenAiResponseFormat> response_format;
  std::optional<double> temperature;
  std::optional<double> top_p;
  std::optional<std::uint32_t> max_tokens;
  std::optional<std::uint32_t> max_completion_tokens;
  std::optional<std::uint32_t> seed;
  std::optional<std::string_view> reasoning_effort;
  schemacpp::literal<true> stream{};
  OpenAiStreamOptions stream_options{};
};

// Concatenates the message's text blocks. The single-block case - what a turn
// actually commits - borrows the block's bytes; anything else is joined once
// into storage the encode owns.
[[nodiscard]] std::string_view message_text(const Message& message, OwnedText& owned) {
  const TextBlock* single = nullptr;
  std::size_t blocks = 0;
  std::size_t bytes = 0;
  for (const auto& block : message.content) {
    if (const auto* text = std::get_if<TextBlock>(&block)) {
      single = text;
      ++blocks;
      bytes += text->text.size();
    }
  }
  if (blocks == 1) {
    return single->text;
  }
  auto& text = owned.emplace_back();
  text.reserve(bytes);
  for (const auto& block : message.content) {
    if (const auto* part = std::get_if<TextBlock>(&block)) {
      text.append(part->text);
    }
  }
  return text;
}

[[nodiscard]] Result<OpenAiToolCall> encode_tool_call(const ToolCallBlock& call) {
  if (call.id.empty() || call.name.empty()) {
    return err(ErrorCategory::invalid_config,
               "OpenAI assistant tool calls require nonempty IDs and names");
  }
  return validate_json_object(call.arguments.text, ErrorCategory::invalid_config,
                              "OpenAI tool arguments must be a JSON object")
      .transform([&call] {
        return OpenAiToolCall{
            .id = call.id,
            .function =
                OpenAiCallFunction{.name = call.name, .arguments = call.arguments.text},
        };
      });
}

[[nodiscard]] Result<OpenAiMessage> encode_tool_result(const ToolResultBlock& result,
                                                       OwnedText& owned) {
  if (result.tool_call_id.empty()) {
    return err(ErrorCategory::invalid_config,
               "OpenAI tool results require a nonempty call ID");
  }
  return tool_result_content(result.result, owned)
      .transform([&result](const std::string_view content) {
        return OpenAiMessage{
            .role = "tool",
            .content = content,
            .tool_call_id = result.tool_call_id,
            .tool_calls = std::nullopt,
        };
      });
}

// A user message is either plain text or a run of tool results, each of which
// becomes its own `tool` message. The shape is checked before anything is
// appended.
[[nodiscard]] Status encode_user_message(std::vector<OpenAiMessage>& encoded,
                                         OwnedText& owned, const Message& message) {
  bool saw_text = false;
  bool saw_result = false;
  for (const auto& block : message.content) {
    if (std::holds_alternative<TextBlock>(block)) {
      saw_text = true;
    } else if (std::holds_alternative<ToolResultBlock>(block)) {
      saw_result = true;
    } else {
      return err(ErrorCategory::invalid_config,
                 "OpenAI user messages cannot contain tool calls");
    }
  }
  if (saw_text && saw_result) {
    return err(ErrorCategory::invalid_config,
               "OpenAI user messages cannot mix text and tool results");
  }
  if (!saw_result) {
    encoded.push_back(OpenAiMessage{.role = "user",
                                    .content = message_text(message, owned),
                                    .tool_call_id = std::nullopt,
                                    .tool_calls = std::nullopt});
    return {};
  }
  for (const auto& block : message.content) {
    auto value = encode_tool_result(std::get<ToolResultBlock>(block), owned);
    if (!value) {
      return std::unexpected(std::move(value.error()));
    }
    encoded.push_back(std::move(*value));
  }
  return {};
}

[[nodiscard]] Status encode_assistant_message(std::vector<OpenAiMessage>& encoded,
                                              OwnedText& owned,
                                              const Message& message) {
  std::vector<OpenAiToolCall> calls{};
  for (const auto& block : message.content) {
    if (std::holds_alternative<TextBlock>(block)) {
      continue;
    }
    const auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      return err(ErrorCategory::invalid_config,
                 "OpenAI assistant messages cannot contain tool results");
    }
    auto wire = encode_tool_call(*call);
    if (!wire) {
      return std::unexpected(std::move(wire.error()));
    }
    calls.push_back(*wire);
  }

  OpenAiMessage value{.role = "assistant",
                      .content = message_text(message, owned),
                      .tool_call_id = std::nullopt,
                      .tool_calls = std::nullopt};
  if (!calls.empty()) {
    if (value.content->empty()) {
      value.content.reset();
    }
    value.tool_calls = std::move(calls);
  }
  encoded.push_back(std::move(value));
  return {};
}

[[nodiscard]] Status append_tool(std::vector<OpenAiTool>& encoded,
                                 const ToolDefinition& tool) {
  if (tool.name.empty()) {
    return err(ErrorCategory::invalid_config, "OpenAI tools require a nonempty name");
  }
  return embedded_object_root(tool.input_schema.text,
                              "OpenAI tool schema must be a JSON object")
      .transform([&] {
        encoded.push_back(OpenAiTool{
            .function =
                OpenAiToolFunction{
                    .name = tool.name,
                    .description = tool.description,
                    .parameters = tool.input_schema,
                    .strict = strict_flag(tool.strict),
                },
        });
      });
}

[[nodiscard]] OpenAiResponseFormat response_format(const AnswerFormat& format) {
  return OpenAiResponseFormat{
      .json_schema =
          {
              .name = format.name,
              .description = format.description.empty()
                                 ? std::nullopt
                                 : std::optional<std::string_view>{format.description},
              .schema = format.wire_schema,
              .strict = strict_flag(format.strict),
          },
  };
}

// Whether the request goes to OpenAI's own service, there or on Azure. It differs from
// the servers that copy its protocol in two ways: its current models refuse
// `max_tokens`, the only name most of the others document, and it shows the model the
// schema of the answer.
[[nodiscard]] bool openai_service(const std::string_view base_url) {
  auto authority = base_url.substr(base_url.find("://") + 3);
  authority = authority.substr(0, authority.find('/'));
  authority.remove_prefix(authority.rfind('@') + 1);
  std::string host{authority.substr(0, authority.find(':'))};
  std::ranges::transform(host, host.begin(), [](const unsigned char byte) {
    return static_cast<char>(std::tolower(byte));
  });
  return host == "api.openai.com" || host.ends_with(".openai.azure.com");
}

// Servers such as Ollama hold the reply to the schema without showing it to the model,
// which then never reads a description. The schema goes to the end of the last message,
// a user text or a tool result. There it leaves the prompt a server cached during the
// tool rounds intact, and a message of its own would be refused by chat templates such
// as Mistral's, which allow no user message after another or after a tool result.
void show_schema(OpenAiMessage& last, const AnswerFormat& format, OwnedText& owned) {
  const auto content = last.content.value_or("");
  if (content.ends_with(format.schema.text)) {
    return; // A correction, which quotes the schema already.
  }
  last.content = owned.emplace_back(
      std::string{content}
          .append("\n\nReply with only a JSON object, without any other text or a code "
                  "fence. It must match this JSON Schema:\n")
          .append(format.schema.text));
}

[[nodiscard]] Result<std::string> make_request_body(const Config& config,
                                                    const ModelRequest& request) {
  OwnedText owned{};
  std::vector<OpenAiMessage> messages{};
  messages.reserve(request.message_count() + 1U);
  if (!request.system_prompt.empty()) {
    messages.push_back(OpenAiMessage{.role = "system",
                                     .content = request.system_prompt,
                                     .tool_call_id = std::nullopt,
                                     .tool_calls = std::nullopt});
  }
  if (auto status = for_each_request_message(
          request,
          [&messages, &owned](const Message& message) {
            return message.role == Role::user
                       ? encode_user_message(messages, owned, message)
                       : encode_assistant_message(messages, owned, message);
          });
      !status) {
    return std::unexpected(std::move(status.error()));
  }

  const auto is_openai = openai_service(config.base_url);
  if (request.answer_format && !is_openai) {
    show_schema(messages.back(), *request.answer_format, owned);
  }

  return encode_tools<OpenAiTool>(request, append_tool)
      .and_then([&](std::optional<std::vector<OpenAiTool>> tools) {
        const auto disable_tools = tools.has_value() && request.disable_tools;
        const auto& sampling = request.sampling;
        const OpenAiBody body{
            .model = request.model,
            .messages = std::move(messages),
            .tools = std::move(tools),
            .tool_choice = disable_tools ? std::optional{schemacpp::literal<"none">{}}
                                         : std::nullopt,
            .response_format =
                request.answer_format
                    ? std::optional{response_format(*request.answer_format)}
                    : std::nullopt,
            .temperature = sampling.temperature,
            .top_p = sampling.top_p,
            .max_tokens = is_openai ? std::nullopt : sampling.max_tokens,
            .max_completion_tokens = is_openai ? sampling.max_tokens : std::nullopt,
            .seed = sampling.seed,
            .reasoning_effort = config.reasoning_mode == ReasoningMode::disabled
                                    ? std::optional<std::string_view>{"none"}
                                    : std::nullopt,
        };
        return encode_request_body(body, "OpenAI");
      });
}

// ---------------------------------------------------------------------------
// Stream wire types and decoding
// ---------------------------------------------------------------------------

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiFunctionFragment {
  [[= schemacpp::length{.min = 1}]] std::optional<std::string> name;
  std::optional<std::string> arguments;
};

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiToolFragment {
  std::size_t index;
  [[= schemacpp::length{.min = 1}]] std::optional<std::string> id;
  std::optional<schemacpp::literal<"function">> type;
  std::optional<OpenAiFunctionFragment> function;
};

// `function_call` is the deprecated legacy field: any value but null is refused.
// `refusal` streams the model's explanation in place of `content` when it declines;
// it was not always in the protocol, so a server's own use of the name is ignored.
struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiDelta {
  std::optional<schemacpp::literal<"assistant">> role;
  std::optional<std::string> content;
  [[= schemacpp::default_on_error]] std::optional<std::string> refusal;
  std::optional<std::vector<OpenAiToolFragment>> tool_calls;
  std::optional<schemacpp::Json> function_call;
};

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiChoice {
  schemacpp::literal<0> index;
  OpenAiDelta delta;
  std::optional<std::string> finish_reason;
};

struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiPromptDetails {
  std::optional<std::uint64_t> cached_tokens;
};

// `prompt_tokens` already counts the cached tokens. Not every server sends the details,
// so ones of another shape read as absent.
struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiUsage {
  std::optional<std::uint64_t> prompt_tokens;
  std::optional<std::uint64_t> completion_tokens;
  [[= schemacpp::default_on_error]] std::optional<OpenAiPromptDetails>
      prompt_tokens_details;
};

// `id` and `object` are checked only beside a choice. Azure opens a stream with a chunk
// that holds content filter results, no choices, and empty strings here.
struct[[ = schemacpp::ignore_unknown, = schemacpp::skip_null ]] OpenAiChunk {
  std::string id{};
  std::string object{};
  std::inplace_vector<OpenAiChoice, 1> choices;
  std::optional<OpenAiUsage> usage;
};

// Deliberately divergent from the Anthropic adapter: OpenAI usage objects
// replace the running totals, so a missing field zeroes the count instead of
// preserving the previous value.
void apply_usage(const std::optional<OpenAiUsage>& reported, Usage& usage) {
  if (reported) {
    usage.input_tokens = reported->prompt_tokens.value_or(0);
    // Bounded, because Usage::input_tokens includes the cached tokens by definition.
    usage.cached_input_tokens =
        std::min(reported->prompt_tokens_details.value_or(OpenAiPromptDetails{})
                     .cached_tokens.value_or(0),
                 usage.input_tokens);
    usage.output_tokens = reported->completion_tokens.value_or(0);
  }
}

[[nodiscard]] Result<FinishReason> decode_finish(const std::string_view reason) {
  if (reason == "stop") {
    return FinishReason::completed;
  }
  if (reason == "length") {
    return FinishReason::length;
  }
  if (reason == "tool_calls") {
    return FinishReason::tool_use;
  }
  if (reason == "function_call") {
    return err(
        ErrorCategory::protocol,
        "OpenAI returned the unsupported deprecated function_call finish reason");
  }
  return FinishReason::unknown;
}

// OpenAI's own aliases, then the error types both dialects share.
[[nodiscard]] ErrorCategory
openai_error_category(const std::string_view token) noexcept {
  if (token == "invalid_api_key") {
    return ErrorCategory::authentication;
  }
  if (token == "rate_limit_exceeded" || token == "insufficient_quota") {
    return ErrorCategory::rate_limit;
  }
  if (token == "server_error") {
    return ErrorCategory::network;
  }
  return error_category(token);
}

// A payload that carries an `error` member. Only the error's identifiers are read;
// a payload whose error cannot be read at all reads as one without them.
struct[[
  = schemacpp::ignore_unknown, = schemacpp::skip_null, = schemacpp::default_on_error
]] OpenAiErrorPayload {
  std::optional<ProviderErrorBody> error;
};

// Picks the token that names the error. A "type" or "code" string that maps to a
// specific category wins, type first; otherwise the first of the two that is
// present labels a protocol error, and a numeric "code" is the last resort.
[[nodiscard]] Error stream_error(const schemacpp::JsonView& root) {
  constexpr auto message =
      std::string_view{"OpenAI-compatible stream returned an error"};
  const auto error =
      schemacpp::decode<OpenAiErrorPayload>(root).value_or(OpenAiErrorPayload{}).error;
  const auto* const code_value = error && error->code ? &*error->code : nullptr;
  const auto* const code_text =
      code_value != nullptr ? std::get_if<std::string>(code_value) : nullptr;
  const auto* const numeric =
      code_value != nullptr ? std::get_if<std::uint64_t>(code_value) : nullptr;
  const auto type = error_type(error);
  const auto code =
      code_text != nullptr ? sanitize_error_token(*code_text) : std::nullopt;
  for (const auto* token : {&type, &code}) {
    if (*token) {
      const auto category = openai_error_category(**token);
      if (category != ErrorCategory::protocol) {
        return provider_error(category, message, "openai:" + **token, root);
      }
    }
  }
  std::string token = type ? *type : code.value_or("unknown_error");
  if (!type && !code && numeric != nullptr) {
    token = std::to_string(*numeric);
  }
  return provider_error(ErrorCategory::protocol, message, "openai:" + token, root);
}

// Records a streamed tool id or name. Either may repeat across fragments, but
// never change; the codec has already rejected an empty one.
[[nodiscard]] Status apply_tool_string(const std::optional<std::string>& value,
                                       const std::string_view field,
                                       std::string& destination) {
  if (!value) {
    return {};
  }
  if (!destination.empty() && destination != *value) {
    return err(ErrorCategory::protocol,
               "OpenAI streamed tool " + std::string{field} + " changed mid-stream");
  }
  destination = *value;
  return {};
}

struct Decoder {
  ProviderDecodeState& state;
  OpenAiProviderDecodeState& decode;
  std::vector<ProviderEvent>& out;

  [[nodiscard]] OpenAiToolDecodeState& indexed_tool(const std::size_t index) {
    auto position = std::lower_bound(
        decode.tool_calls.begin(), decode.tool_calls.end(), index,
        [](const OpenAiToolDecodeState& tool, const std::size_t candidate) {
          return tool.index < candidate;
        });
    if (position == decode.tool_calls.end() || position->index != index) {
      position =
          decode.tool_calls.insert(position, OpenAiToolDecodeState{.index = index});
    }
    return *position;
  }

  [[nodiscard]] Status apply_tool_fragment(const OpenAiToolFragment& fragment) {
    auto& tool = indexed_tool(fragment.index);
    if (auto id = apply_tool_string(fragment.id, "id", tool.id); !id) {
      return id;
    }
    // The codec admits only the function type, so any type marks the call typed.
    if (fragment.type) {
      tool.typed = true;
    }
    if (fragment.function) {
      if (auto name = apply_tool_string(fragment.function->name, "name", tool.name);
          !name) {
        return name;
      }
      if (fragment.function->arguments) {
        if (auto args = append_tool_arguments(
                tool.arguments, *fragment.function->arguments,
                state.max_tool_arguments_bytes,
                "OpenAI tool arguments exceed the configured byte limit");
            !args) {
          return args;
        }
      }
    }
    state.semantic_output_consumed = true;
    return {};
  }

  // A response that was refused or that reached its token limit may end anywhere,
  // even before a call's name. Its calls still go to TurnMachine, which fails the
  // turn with the real cause and runs none of them.
  [[nodiscard]] Status finalize_tools() {
    const auto cut_short = state.response.refusal.has_value() ||
                           state.response.finish_reason == FinishReason::length;
    std::size_t expected_index = 0;
    for (auto& tool : decode.tool_calls) {
      if (!cut_short && (tool.index != expected_index || tool.id.empty() ||
                         tool.name.empty() || !tool.typed)) {
        return err(ErrorCategory::protocol,
                   "OpenAI streamed tool calls are incomplete or noncontiguous");
      }
      state.response.content.push_back(ToolCallBlock{
          .id = std::move(tool.id),
          .name = std::move(tool.name),
          .arguments = schemacpp::Json{.text = std::move(tool.arguments)},
      });
      ++expected_index;
    }
    return {};
  }

  [[nodiscard]] Status apply_text_delta(std::optional<std::string>& content) {
    if (!content || content->empty()) {
      return {};
    }
    // Tool calls join the content only at the finish reason, after which every
    // delta is refused, so until then the content is empty or one text block.
    if (state.response.content.empty()) {
      state.response.content.push_back(TextBlock{});
    }
    auto* destination = std::get_if<TextBlock>(&state.response.content.front());
    if (destination == nullptr) {
      return err(ErrorCategory::protocol,
                 "OpenAI streamed text targeted a non-text content block");
    }
    append_text_delta(destination->text, std::move(*content), state, out);
    return {};
  }

  [[nodiscard]] ModelRefusal& refusal() {
    auto& refusal = state.response.refusal;
    return refusal ? *refusal : refusal.emplace();
  }

  [[nodiscard]] Status apply_choice(OpenAiChunk& chunk) {
    auto& choice = chunk.choices.front();
    if (decode.finish_observed) {
      return err(ErrorCategory::protocol,
                 "OpenAI stream emitted semantic data after its finish reason");
    }
    if (choice.delta.function_call) {
      return err(ErrorCategory::protocol,
                 "OpenAI returned the unsupported deprecated function_call field");
    }
    if (auto text = apply_text_delta(choice.delta.content); !text) {
      return text;
    }
    if (choice.delta.refusal && !choice.delta.refusal->empty()) {
      refusal().message.append(*choice.delta.refusal);
    }
    if (choice.delta.tool_calls) {
      for (const auto& fragment : *choice.delta.tool_calls) {
        if (auto applied = apply_tool_fragment(fragment); !applied) {
          return applied;
        }
      }
    }
    apply_usage(chunk.usage, state.response.usage);
    if (!choice.finish_reason) {
      return {};
    }
    if (*choice.finish_reason == "content_filter") {
      refusal().detail = "openai:content_filter";
    }
    return decode_finish(*choice.finish_reason)
        .and_then([this](const FinishReason finish) {
          state.response.finish_reason = finish;
          decode.finish_observed = true;
          return finalize_tools();
        });
  }

  [[nodiscard]] Status apply_chunk(OpenAiChunk& chunk) {
    if (chunk.choices.empty()) {
      // The usage report that ends a stream, or a chunk with nothing to read.
      apply_usage(chunk.usage, state.response.usage);
      return {};
    }
    if (chunk.id.empty() || chunk.object != "chat.completion.chunk") {
      return err(ErrorCategory::protocol,
                 "OpenAI stream data with a choice is not a chat completion chunk");
    }
    if (decode.chunk_id.empty()) {
      decode.chunk_id = chunk.id;
    } else if (decode.chunk_id != chunk.id) {
      return err(ErrorCategory::protocol, "OpenAI stream chunk ID changed mid-stream");
    }
    return apply_choice(chunk);
  }
};

class OpenAiAdapter final : public ProviderAdapter {
public:
  // Ollama, for one, stops calling tools when a request carries both a response format
  // and tools, and invents the answer instead. A server gives no sign of which way it
  // behaves, so no request of this dialect carries both.
  [[nodiscard]] Result<AnswerFormat> answer_format(const schemacpp::Json& schema,
                                                   const bool strict) const override {
    return AnswerFormat{
        .schema = schema,
        .wire_schema = schema,
        .strict = strict || openai_accepts_strict(schema),
        .beside_tools = false,
    };
  }

  [[nodiscard]] Result<TransportRequest>
  make_request(const Config& config, const ModelRequest& request) const override {
    return make_request_body(config, request).transform([&](std::string body) {
      std::vector<HttpHeader> headers{
          HttpHeader{.name = "content-type", .value = "application/json"},
          HttpHeader{.name = "accept", .value = "text/event-stream"},
      };
      if (!config.api_key.empty()) {
        headers.push_back(HttpHeader{
            .name = "authorization",
            .value = "Bearer " + config.api_key,
        });
      }
      return transport_request(
          config, endpoint_url(config.base_url, "/v1/chat/completions", "/v1"),
          std::move(headers), std::move(body), "openai");
    });
  }

  // The two adjacent string views are the shape ProviderAdapter declares.
  // NOLINTBEGIN(bugprone-easily-swappable-parameters)
  [[nodiscard]] Status
  parse_stream_event(const std::string_view event_name, const std::string_view data,
                     ProviderDecodeState& state,
                     std::vector<ProviderEvent>& out) const override {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    return begin_event<OpenAiProviderDecodeState>(state, "OpenAI")
        .and_then([&](OpenAiProviderDecodeState* decode) -> Status {
          // A named event other than `message` or `error` is optional: ignored
          // before the finish reason and refused after it. A payload that is an
          // error root is an error a server mislabeled and surfaces either way.
          if (event_name != "message" && event_name != "error") {
            auto root = parse_payload(data, "OpenAI");
            if (root && root->find("error")) {
              return std::unexpected(stream_error(*root));
            }
            if (decode->finish_observed) {
              return err(
                  ErrorCategory::protocol,
                  "OpenAI stream emitted an optional event after its finish reason");
            }
            return {};
          }
          if (data == "[DONE]") {
            if (event_name != "message") {
              return err(ErrorCategory::protocol,
                         "OpenAI named error event cannot contain the terminal marker");
            }
            if (!decode->finish_observed) {
              return err(ErrorCategory::protocol,
                         "OpenAI stream ended before a complete finish reason");
            }
            complete_response(state, out);
            return {};
          }
          auto root = parse_payload(data, "OpenAI");
          if (!root) {
            return std::unexpected(std::move(root.error()));
          }
          if (event_name == "error" || root->find("error")) {
            return std::unexpected(stream_error(*root));
          }
          return decode_payload<OpenAiChunk>(*root, "OpenAI")
              .and_then([&](OpenAiChunk chunk) {
                return Decoder{.state = state, .decode = *decode, .out = out}
                    .apply_chunk(chunk);
              });
        });
  }
};

} // namespace

std::unique_ptr<ProviderAdapter> make_openai_adapter() {
  return std::make_unique<OpenAiAdapter>();
}

} // namespace harnesscpp::detail
