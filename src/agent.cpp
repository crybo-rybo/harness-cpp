#include "core/model.hpp"
#include "core/provider.hpp"
#include "http.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "kernel/sse.hpp"
#include "kernel/transport/transport.hpp"
#include "provider/shared.hpp"
#include "runtime/tool_dispatch.hpp"
#include "runtime/tool_registry_impl.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/agent.hpp>
#include <limits>
#include <optional>
#include <ranges>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp {
namespace {

using detail::make_error;

constexpr std::size_t max_tool_argument_depth = schemacpp::max_json_depth - 5;

[[nodiscard]] Status invalid_config(std::string message) {
  return std::unexpected(make_error(ErrorCategory::invalid_config, std::move(message)));
}

[[nodiscard]] bool valid_http_url(const std::string_view value) noexcept {
  constexpr std::string_view http{"http://"};
  constexpr std::string_view https{"https://"};
  const auto scheme_size = value.starts_with(https)
                               ? https.size()
                               : (value.starts_with(http) ? http.size() : 0);
  if (scheme_size == 0 || scheme_size == value.size() ||
      value.find_first_of("?# \t\r\n") != std::string_view::npos) {
    return false;
  }
  return !value.substr(scheme_size, value.find('/', scheme_size) - scheme_size).empty();
}

[[nodiscard]] bool collides_with_managed_header(const std::string_view name) noexcept {
  constexpr std::array<std::string_view, 5> managed{
      "content-type", "accept", "authorization", "x-api-key", "anthropic-version",
  };
  return std::ranges::any_of(managed, [name](const std::string_view reserved) {
    return detail::transport_policy::header_name_equal(name, reserved);
  });
}

[[nodiscard]] Status validate_agent_config(const AgentConfig& config) {
  if (!valid_http_url(config.base_url)) {
    return invalid_config("base_url must be an absolute HTTP or HTTPS URL");
  }
  if (config.model.empty()) {
    return invalid_config("model must not be empty");
  }
  if (config.dialect != ProviderDialect::openai_compatible) {
    return invalid_config(
        "only ProviderDialect::openai_compatible is supported in this milestone");
  }
  if (config.api_key.find_first_of("\r\n") != std::string::npos) {
    return invalid_config("api_key must contain no line breaks");
  }
  if (config.reasoning_mode != ReasoningMode::provider_default &&
      config.reasoning_mode != ReasoningMode::disabled) {
    return invalid_config("reasoning_mode is invalid");
  }
  const auto& sampling = config.sampling;
  if (sampling.temperature &&
      (!std::isfinite(*sampling.temperature) || *sampling.temperature < 0.0 ||
       *sampling.temperature > 2.0)) {
    return invalid_config("OpenAI temperature must be finite and between 0 and 2");
  }
  if (sampling.top_p && (!std::isfinite(*sampling.top_p) || *sampling.top_p < 0.0 ||
                         *sampling.top_p > 1.0)) {
    return invalid_config("OpenAI top_p must be finite and between 0 and 1");
  }
  if (sampling.max_tokens && *sampling.max_tokens == 0) {
    return invalid_config("OpenAI max_tokens must be greater than 0 when set");
  }
  if (auto timeouts = detail::transport_policy::validate_timeouts(config.timeouts);
      !timeouts) {
    return timeouts;
  }
  const auto& limits = config.limits;
  if (limits.max_sse_event_bytes == 0 || limits.max_response_bytes == 0 ||
      limits.max_tool_arguments_bytes == 0 || limits.max_tool_result_bytes == 0 ||
      limits.max_conversation_bytes == 0) {
    return invalid_config("agent limits must be greater than 0");
  }
  if (config.system_prompt.size() > limits.max_conversation_bytes) {
    return invalid_config("system_prompt exceeds max_conversation_bytes");
  }
  if (config.max_tool_rounds == 0) {
    return invalid_config("max_tool_rounds must be greater than 0");
  }
  if (config.max_tool_calls_per_run == 0) {
    return invalid_config("max_tool_calls_per_run must be greater than 0");
  }
  if (!detail::transport_policy::validate_headers(config.extra_headers)) {
    return invalid_config("extra header name or value is invalid");
  }
  if (std::ranges::any_of(config.extra_headers, [](const HttpHeader& header) {
        return collides_with_managed_header(header.name);
      })) {
    return invalid_config("extra header collides with a harness-cpp-managed header");
  }
  constexpr std::string_view control{"\0\r\n", 3};
  constexpr std::string_view control_and_space{"\0\r\n \t", 5};
  if (config.ca_bundle_path.find_first_of(control) != std::string::npos ||
      config.proxy.find_first_of(control_and_space) != std::string::npos) {
    return invalid_config("proxy or CA bundle path contains invalid characters");
  }
  return {};
}

[[nodiscard]] Config to_provider_config(const AgentConfig& config) {
  Config adapted{};
  adapted.base_url = config.base_url;
  adapted.api_key = config.api_key;
  adapted.model = config.model;
  adapted.dialect = config.dialect;
  adapted.sampling = config.sampling;
  adapted.reasoning_mode = config.reasoning_mode;
  adapted.timeouts = config.timeouts;
  adapted.limits.max_sse_event_bytes = config.limits.max_sse_event_bytes;
  adapted.limits.max_response_bytes = config.limits.max_response_bytes;
  adapted.limits.max_tool_arguments_bytes = config.limits.max_tool_arguments_bytes;
  adapted.limits.max_tool_result_bytes = config.limits.max_tool_result_bytes;
  adapted.limits.max_conversation_bytes = config.limits.max_conversation_bytes;
  adapted.tls_verify_peer = config.tls_verify_peer;
  adapted.ca_bundle_path = config.ca_bundle_path;
  adapted.proxy = config.proxy;
  adapted.extra_headers = config.extra_headers;
  return adapted;
}

[[nodiscard]] std::optional<Error>
observed_refusal(detail::ModelResponse& response,
                 const std::string_view fallback_request_id = {}) {
  if (!response.refusal) {
    return std::nullopt;
  }
  auto request_id = std::move(response.provider_request_id);
  if (request_id.empty()) {
    request_id = fallback_request_id;
  }
  return Error{
      .category = ErrorCategory::refused,
      .message = "the model or its provider refused the request",
      .provider_detail = std::move(response.refusal->detail),
      .provider_message = std::move(response.refusal->message),
      .provider_request_id = std::move(request_id),
  };
}

// Sends one complete model request over blocking HTTP, feeds the SSE stream into
// the provider decoder, and returns the decoded response.
[[nodiscard]] Result<detail::ModelResponse>
request_model(const detail::ProviderAdapter& provider, const Config& provider_config,
              const detail::ModelRequest& request, const AgentLimits& limits) {
  auto wire_request = provider.make_request(provider_config, request);
  if (!wire_request) {
    return std::unexpected(std::move(wire_request.error()));
  }

  detail::SseParser parser{limits.max_sse_event_bytes};
  detail::ProviderDecodeState decode{
      .max_tool_arguments_bytes = limits.max_tool_arguments_bytes,
  };
  std::vector<detail::SseEvent> sse_events{};
  std::vector<detail::ProviderEvent> provider_events{};
  std::optional<detail::ModelResponse> completed{};

  auto consume_sse = [&]() -> Status {
    for (const auto& sse : sse_events) {
      provider_events.clear();
      if (auto status =
              provider.parse_stream_event(sse.name, sse.data, decode, provider_events);
          !status) {
        return status;
      }
      for (auto& event : provider_events) {
        if (auto* done = std::get_if<detail::ProviderCompleted>(&event)) {
          if (completed) {
            return std::unexpected(
                make_error(ErrorCategory::protocol,
                           "provider stream emitted more than one completion"));
          }
          completed = std::move(done->response);
        }
      }
    }
    return {};
  };

  auto transfer = detail::http_post(*wire_request, [&](const std::string_view chunk) {
    sse_events.clear();
    if (auto status = parser.push(chunk, sse_events); !status) {
      return status;
    }
    return consume_sse();
  });

  auto refusal_or = [&](Error error, const std::string_view fallback_request_id = {}) {
    auto& partial = completed ? *completed : decode.response;
    const auto request_id = fallback_request_id.empty()
                                ? std::string_view{error.provider_request_id}
                                : fallback_request_id;
    if (auto refusal = observed_refusal(partial, request_id)) {
      return std::unexpected(std::move(*refusal));
    }
    return std::unexpected(std::move(error));
  };

  if (!transfer) {
    return refusal_or(std::move(transfer.error()));
  }
  sse_events.clear();
  if (auto status = parser.finish(sse_events); !status) {
    return refusal_or(std::move(status.error()), transfer->provider_request_id);
  }
  if (auto status = consume_sse(); !status) {
    return refusal_or(std::move(status.error()), transfer->provider_request_id);
  }
  if (!completed) {
    return refusal_or(make_error(ErrorCategory::protocol,
                                 "provider stream ended without a completion event"),
                      transfer->provider_request_id);
  }
  auto response = std::move(*completed);
  if (response.provider_request_id.empty()) {
    response.provider_request_id = std::move(transfer->provider_request_id);
  }
  return response;
}

[[nodiscard]] bool add_tokens(std::uint64_t& total,
                              const std::uint64_t count) noexcept {
  if (count > std::numeric_limits<std::uint64_t>::max() - total) {
    return false;
  }
  total += count;
  return true;
}

[[nodiscard]] bool accumulate_usage(Usage& total, const Usage& delta) noexcept {
  return add_tokens(total.input_tokens, delta.input_tokens) &&
         add_tokens(total.output_tokens, delta.output_tokens) &&
         add_tokens(total.cached_input_tokens, delta.cached_input_tokens) &&
         add_tokens(total.cache_write_input_tokens, delta.cache_write_input_tokens);
}

[[nodiscard]] std::size_t
committed_payload_bytes(const std::string_view system_prompt,
                        const std::vector<Message>& history) noexcept {
  std::size_t total = system_prompt.size();
  for (const auto& message : history) {
    total =
        detail::saturating_payload_add(total, detail::message_payload_bytes(message));
  }
  return total;
}

[[nodiscard]] Status reserve_conversation_bytes(std::size_t& used,
                                                const std::size_t added,
                                                const std::size_t limit,
                                                const std::string_view message) {
  if (added > limit || used > limit - added) {
    return std::unexpected(
        make_error(ErrorCategory::resource_limit, std::string{message}));
  }
  used += added;
  return {};
}

// Validates a complete model response before any tool handler runs or history commits.
// Returns one slot per ToolCallBlock: nullopt for valid canonicalized arguments, or a
// bounded model-visible Error when the model sent malformed/non-object arguments.
[[nodiscard]] Result<std::vector<std::optional<Error>>>
validate_response(detail::ModelResponse& response, const AgentConfig& config,
                  const bool tools_offered,
                  const std::vector<std::string>& seen_call_ids) {
  if (auto refusal = observed_refusal(response)) {
    return std::unexpected(std::move(*refusal));
  }
  std::erase_if(response.content, [](const ContentBlock& block) {
    const auto* text = std::get_if<TextBlock>(&block);
    return text != nullptr && text->text.empty();
  });

  const bool has_tool_call =
      std::ranges::any_of(response.content, [](const ContentBlock& block) {
        return std::holds_alternative<ToolCallBlock>(block);
      });
  if (response.finish_reason == FinishReason::length &&
      (has_tool_call || response.content.empty())) {
    std::string message =
        "model output reached its token limit (SamplingConfig::max_tokens";
    message.append(config.sampling.max_tokens
                       ? " = " + std::to_string(*config.sampling.max_tokens)
                       : " is not set, so the server chose the limit");
    message.append(") before ");
    message.append(has_tool_call ? "finishing a tool call"
                                 : "producing any text or tool call");
    return std::unexpected(
        make_error(ErrorCategory::resource_limit, std::move(message)));
  }

  std::vector<std::optional<Error>> argument_errors{};
  std::vector<std::string> response_ids{};

  for (auto& block : response.content) {
    if (std::holds_alternative<TextBlock>(block)) {
      continue;
    }
    auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      return std::unexpected(make_error(
          ErrorCategory::protocol, "assistant response contains a tool-result block"));
    }
    if (response.finish_reason != FinishReason::tool_use &&
        response.finish_reason != FinishReason::completed) {
      return std::unexpected(
          make_error(ErrorCategory::protocol,
                     "model returned tool calls without a successful finish reason"));
    }
    if (call->id.empty() || call->name.empty()) {
      return std::unexpected(make_error(ErrorCategory::protocol,
                                        "tool calls require non-empty IDs and names"));
    }
    if (std::ranges::contains(response_ids, call->id) ||
        std::ranges::contains(seen_call_ids, call->id)) {
      return std::unexpected(make_error(ErrorCategory::protocol,
                                        "tool-call IDs must be unique within a run"));
    }
    response_ids.push_back(call->id);

    auto reject_args = [&call](Error error) -> std::optional<Error> {
      call->arguments.text = "{}";
      error.model_message = error.message;
      error.tool_stage = schemacpp::ErrorStage::arguments;
      return error;
    };

    const std::string_view raw_args =
        call->arguments.text.empty() ? std::string_view{"{}"} : call->arguments.text;
    auto parsed = detail::parse_json_object(raw_args, ErrorCategory::tool,
                                            "the arguments must be one JSON object",
                                            {.reject_duplicate_keys = true});
    if (!parsed) {
      argument_errors.push_back(reject_args(std::move(parsed.error())));
      continue;
    }
    if (parsed->depth() > max_tool_argument_depth) {
      argument_errors.push_back(reject_args(make_error(
          ErrorCategory::tool, "the arguments nest arrays and objects too deeply")));
      continue;
    }
    auto canonical = parsed->to_json();
    if (canonical.text.size() > config.limits.max_tool_arguments_bytes) {
      return std::unexpected(
          make_error(ErrorCategory::resource_limit,
                     "tool-call arguments exceed the configured byte limit"));
    }
    call->arguments = std::move(canonical);
    argument_errors.push_back(std::nullopt);
  }

  if (response.content.empty()) {
    return std::unexpected(
        make_error(ErrorCategory::protocol, "model response contained no content"));
  }
  if (argument_errors.empty() && response.finish_reason == FinishReason::tool_use) {
    return std::unexpected(
        make_error(ErrorCategory::protocol,
                   "model finished with tool_use without calling any tools"));
  }
  if (!argument_errors.empty() && !tools_offered) {
    return std::unexpected(
        make_error(ErrorCategory::protocol,
                   "model returned tool calls when no tools were available"));
  }
  return argument_errors;
}

// Executes one validated round of tool calls in model order on the caller's thread.
[[nodiscard]] Result<Message>
execute_tool_round(const Message& assistant,
                   const std::span<const std::optional<Error>> argument_errors,
                   const std::span<const detail::ToolRegistrationPtr> tools,
                   const std::uint32_t round, const AgentLimits& limits,
                   std::size_t& conversation_bytes,
                   std::vector<std::string>& seen_call_ids) {
  Message results{.role = Role::user};
  results.content.reserve(argument_errors.size());
  std::uint32_t call_index = 0;

  for (const auto& block : assistant.content) {
    const auto* call = std::get_if<ToolCallBlock>(&block);
    if (call == nullptr) {
      continue;
    }
    seen_call_ids.push_back(call->id);

    Result<ToolResultBlock> result;
    if (const auto& arg_error = argument_errors[call_index]) {
      result = detail::error_result(*call, arg_error->model_message,
                                    limits.max_tool_result_bytes);
    } else {
      const ToolCallContext context{
          .call_id = call->id,
          .tool_name = call->name,
          .round = round,
          .index = call_index,
      };
      result =
          detail::dispatch_tool(tools, *call, context, limits.max_tool_result_bytes);
    }
    if (!result) {
      return std::unexpected(std::move(result.error()));
    }
    if (auto budget = reserve_conversation_bytes(
            conversation_bytes, detail::content_payload_bytes(*result),
            limits.max_conversation_bytes,
            "tool results exceed the remaining conversation byte limit");
        !budget) {
      return std::unexpected(std::move(budget.error()));
    }
    results.content.emplace_back(std::move(*result));
    ++call_index;
  }
  return results;
}

[[nodiscard]] Result<Reply>
commit_reply(std::vector<Message>& history, std::vector<Message>& staged,
             detail::ModelResponse response, const Usage& usage,
             const std::uint32_t tool_round_count, const std::uint32_t tool_call_count,
             const std::string_view secret_key, std::size_t& conversation_bytes,
             const std::size_t max_conversation_bytes) {
  Message assistant{.role = Role::assistant, .content = std::move(response.content)};
  if (auto budget = reserve_conversation_bytes(
          conversation_bytes, detail::message_payload_bytes(assistant),
          max_conversation_bytes,
          "completion exceeds the remaining conversation byte limit");
      !budget) {
    return std::unexpected(std::move(budget.error()));
  }

  std::string text;
  for (const auto& block : assistant.content) {
    if (const auto* part = std::get_if<TextBlock>(&block)) {
      text.append(part->text);
    }
  }
  staged.push_back(std::move(assistant));
  history.reserve(history.size() + staged.size());
  for (auto& message : staged) {
    history.push_back(std::move(message));
  }

  std::string request_id = std::move(response.provider_request_id);
  if (detail::contains_secret(request_id, secret_key)) {
    request_id.clear();
  }
  return Reply{
      .text = std::move(text),
      .finish_reason = response.finish_reason,
      .usage = usage,
      .provider_request_id = std::move(request_id),
      .tool_round_count = tool_round_count,
      .tool_call_count = tool_call_count,
  };
}

} // namespace

Agent::Agent(AgentConfig config, ToolRegistry tools) noexcept
    : config_(std::move(config)), tools_(std::move(tools)), active_(true) {}

Agent::~Agent() = default;

Agent::Agent(Agent&& other) noexcept
    : config_(std::move(other.config_)), tools_(std::move(other.tools_)),
      history_(std::move(other.history_)),
      active_(std::exchange(other.active_, false)) {}

Agent& Agent::operator=(Agent&& other) noexcept {
  if (this != &other) {
    config_ = std::move(other.config_);
    tools_ = std::move(other.tools_);
    history_ = std::move(other.history_);
    active_ = std::exchange(other.active_, false);
  }
  return *this;
}

Result<Agent> Agent::create(AgentConfig config, ToolRegistry tools) {
  if (auto valid = validate_agent_config(config); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto http = detail::init_http_client(); !http) {
    return std::unexpected(std::move(http.error()));
  }
  detail::ToolRegistryAccess::ensure_active(tools);
  return Agent{std::move(config), std::move(tools)};
}

ToolRegistry& Agent::tools() noexcept { return tools_; }

const ToolRegistry& Agent::tools() const noexcept { return tools_; }

void Agent::reset() noexcept { history_.clear(); }

const std::vector<Message>& Agent::messages() const noexcept { return history_; }

Result<Reply> Agent::run(const std::string_view user_message) {
  if (!active_) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_state, "Agent is not active"));
  }
  if (user_message.empty()) {
    return std::unexpected(
        make_error(ErrorCategory::invalid_argument, "user message must not be empty"));
  }

  const std::string secret_key = detail::clean_text(config_.api_key);
  auto fail = [&](Error error, std::string request_id = {}) -> Result<Reply> {
    if (error.provider_request_id.empty()) {
      error.provider_request_id = std::move(request_id);
    }
    detail::redact_error(error, secret_key);
    return std::unexpected(std::move(error));
  };

  // 1. Stage the user's message locally alongside borrowed views of history and tools.
  std::size_t conversation_bytes =
      committed_payload_bytes(config_.system_prompt, history_);
  Message prompt{
      .role = Role::user,
      .content = {TextBlock{.text = std::string{user_message}}},
  };
  if (auto budget = reserve_conversation_bytes(
          conversation_bytes, detail::message_payload_bytes(prompt),
          config_.limits.max_conversation_bytes,
          "user message exceeds the configured conversation limit");
      !budget) {
    return fail(std::move(budget.error()));
  }

  const auto provider = detail::make_openai_adapter();
  const Config provider_config = to_provider_config(config_);
  const auto registered_tools = detail::ToolRegistryAccess::entries(tools_);
  detail::ModelRequest request{
      .system_prompt = config_.system_prompt,
      .messages = {std::move(prompt)},
      .model = config_.model,
      .sampling = config_.sampling,
      .borrowed_history = history_,
      .borrowed_tools = detail::ToolRegistryAccess::definitions(tools_),
  };

  Usage total_usage{};
  std::uint32_t tool_round_count = 0;
  std::uint32_t tool_call_count = 0;
  std::vector<std::string> seen_call_ids{};

  while (true) {
    // 2. Ask the model for one complete response over blocking HTTP.
    auto response = request_model(*provider, provider_config, request, config_.limits);
    if (!response) {
      return fail(std::move(response.error()));
    }
    auto request_id = response->provider_request_id;
    if (!accumulate_usage(total_usage, response->usage)) {
      return fail(make_error(ErrorCategory::protocol,
                             "model usage counters overflow the run total"),
                  std::move(request_id));
    }

    auto argument_errors =
        validate_response(*response, config_, !registered_tools.empty(), seen_call_ids);
    if (!argument_errors) {
      return fail(std::move(argument_errors.error()), std::move(request_id));
    }

    // 3. Final response: commit staged exchange and return the answer.
    if (argument_errors->empty()) {
      auto reply =
          commit_reply(history_, request.messages, std::move(*response), total_usage,
                       tool_round_count, tool_call_count, secret_key,
                       conversation_bytes, config_.limits.max_conversation_bytes);
      return reply ? reply : fail(std::move(reply.error()), std::move(request_id));
    }

    // 4. Tool round: enforce round and whole-batch call budgets before any side
    // effects.
    if (tool_round_count >= config_.max_tool_rounds) {
      return fail(make_error(ErrorCategory::max_tool_rounds,
                             "model exceeded the configured tool-round limit"),
                  std::move(request_id));
    }
    const auto batch_size = argument_errors->size();
    const auto remaining_calls = config_.max_tool_calls_per_run - tool_call_count;
    if (batch_size > remaining_calls) {
      return fail(make_error(ErrorCategory::resource_limit,
                             "model exceeded the configured tool-call limit"),
                  std::move(request_id));
    }

    Message assistant{
        .role = Role::assistant,
        .content = std::move(response->content),
    };
    if (auto budget = reserve_conversation_bytes(
            conversation_bytes, detail::message_payload_bytes(assistant),
            config_.limits.max_conversation_bytes,
            "tool response exceeds the remaining conversation byte limit");
        !budget) {
      return fail(std::move(budget.error()), std::move(request_id));
    }

    ++tool_round_count;
    auto tool_results = execute_tool_round(
        assistant, *argument_errors, registered_tools, tool_round_count, config_.limits,
        conversation_bytes, seen_call_ids);
    if (!tool_results) {
      return fail(std::move(tool_results.error()), std::move(request_id));
    }
    tool_call_count += static_cast<std::uint32_t>(batch_size);

    request.messages.push_back(std::move(assistant));
    request.messages.push_back(std::move(*tool_results));
    if (tool_call_count == config_.max_tool_calls_per_run) {
      request.disable_tools = true;
    }
  }
}

} // namespace harnesscpp
