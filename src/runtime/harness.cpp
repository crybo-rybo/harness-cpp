#include "core/provider.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "kernel/retry.hpp"
#include "kernel/transport/curl_transport.hpp"
#include "runtime/config.hpp"
#include "runtime/pump.hpp"
#include "runtime/test_access.hpp"
#include "runtime/tool_registry_impl.hpp"
#include "runtime/turn_impl.hpp"
#include "runtime/worker.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <scry/harness.hpp>
#include <scrydantic/codec.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace scry {
namespace {

[[nodiscard]] std::uint64_t make_retry_jitter_seed(const void* identity) noexcept {
  const auto now = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const auto process = static_cast<std::uint64_t>(::getpid());
  const auto address =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(identity));
  auto seed = now ^ (process << 32U) ^ address;
  try {
    std::random_device entropy;
    seed ^= static_cast<std::uint64_t>(entropy()) << 32U;
    seed ^= static_cast<std::uint64_t>(entropy());
  } catch (...) {
    // Mark the fallback domain; process, time, and allocation identity remain.
    seed ^= std::uint64_t{0xD1B54A32D192ED03};
  }
  return detail::mix_seed(seed);
}

// What the model is told the response tool is for when the host leaves the
// description empty. It says how to answer, not what the answer means; the
// schema's own descriptions carry that.
constexpr std::string_view default_response_description =
    "Give your final answer by calling this tool exactly once, on its own, after "
    "any other tool calls have returned. Its input is the answer.";

// A typed turn's response tool, validated and frozen for the request, and the
// validator its route runs.
struct PreparedResponse {
  std::shared_ptr<const ToolDefinition> tool{};
  AnswerValidator validate{};
};

// A response tool that shared a name with a registered tool could not be told
// apart from it, so the collision is refused before the turn is accepted.
[[nodiscard]] Result<PreparedResponse>
prepare_response(std::optional<ResponseFormat> format, const ToolRegistry& tools) {
  if (!format) {
    return PreparedResponse{};
  }
  if (format->name.empty()) {
    return std::unexpected(detail::make_error(
        ErrorCategory::invalid_argument, "response format name must not be empty"));
  }
  if (tools.contains(format->name)) {
    return std::unexpected(detail::make_error(ErrorCategory::invalid_argument,
                                              "response format name \"" + format->name +
                                                  "\" is a registered tool"));
  }
  auto schema = detail::canonicalize_json_object(
      format->schema, ErrorCategory::invalid_argument,
      "response format schema must be a valid JSON object");
  if (!schema) {
    return std::unexpected(std::move(schema.error()));
  }
  auto description = format->description.empty()
                         ? std::string{default_response_description}
                         : std::move(format->description);
  return PreparedResponse{
      .tool = std::make_shared<const ToolDefinition>(ToolDefinition{
          .name = std::move(format->name),
          .description = std::move(description),
          .input_schema = std::move(*schema),
      }),
      .validate = std::move(format->validate),
  };
}

} // namespace

class Harness::Impl final {
public:
  /// Starts a Harness from components whose entry-point-specific checks have
  /// already succeeded.
  [[nodiscard]] static Result<Harness>
  start(Config config, std::unique_ptr<detail::ProviderAdapter> provider,
        std::unique_ptr<detail::Transport> transport, ToolRegistry tools,
        detail::WorkerEnvironment environment);

  Impl(Config config, std::unique_ptr<detail::ProviderAdapter> provider,
       std::unique_ptr<detail::Transport> transport, ToolRegistry tools,
       detail::WorkerEnvironment environment)
      : config_(std::move(config)), commands_(std::make_shared<detail::CommandQueue>()),
        events_(std::make_shared<detail::EventQueue>()), pump_(events_),
        tools_(std::move(tools)),
        worker_([config = config_, provider = std::move(provider),
                 transport = std::move(transport), commands = commands_,
                 events = events_, environment = std::move(environment)](
                    const std::stop_token& stopped) mutable {
          detail::WorkerActor actor{std::move(config),    std::move(provider),
                                    std::move(transport), std::move(commands),
                                    std::move(events),    std::move(environment)};
          actor.run(stopped);
        }) {
    // An adopted registry that was already moved from would otherwise leave
    // tools() permanently unusable; give this Harness an empty active one.
    detail::ToolRegistryAccess::ensure_active(tools_);
  }

  ~Impl() {
    worker_.request_stop();
    if (worker_.joinable()) {
      worker_.join();
    }
    pump_.shutdown();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  [[nodiscard]] Result<std::shared_ptr<detail::TurnRoute>>
  send(const std::shared_ptr<detail::ConversationState>& conversation, std::string text,
       TurnCallbacks callbacks, std::optional<ResponseFormat> format) {
    if (text.empty()) {
      return std::unexpected(detail::make_error(ErrorCategory::invalid_argument,
                                                "user message must not be empty"));
    }
    auto response = prepare_response(std::move(format), tools_);
    if (!response) {
      return std::unexpected(std::move(response.error()));
    }
    if (conversation->busy) {
      return std::unexpected(detail::make_error(
          ErrorCategory::busy, "Conversation already has a queued or active turn"));
    }
    if (pump_.live_route_count() >= config_.limits.max_pending_turns) {
      return std::unexpected(detail::make_error(
          ErrorCategory::resource_limit, "Harness has reached the pending-turn limit"));
    }
    if (conversation->payload_bytes > config_.limits.max_conversation_bytes ||
        text.size() >
            config_.limits.max_conversation_bytes - conversation->payload_bytes) {
      return std::unexpected(
          detail::make_error(ErrorCategory::resource_limit,
                             "user message exceeds the Conversation byte limit"));
    }
    // A request body holding text that is not UTF-8 would not be JSON, so the text
    // is refused here, before the turn is queued, rather than when its request is
    // encoded. UTF-8 is all that encoding a string checks. It escapes a copy of the
    // text, which can be several times its size, so it runs only once the admission
    // checks above have bounded that size.
    if (!scrydantic::encode(text)) {
      return std::unexpected(detail::make_error(ErrorCategory::invalid_argument,
                                                "user message must be valid UTF-8"));
    }
    if (next_turn_id_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(detail::make_error(
          ErrorCategory::invalid_state, "Harness exhausted its Turn identifiers"));
    }

    const auto turn_id = TurnId{.value = ++next_turn_id_};
    const auto max_exchange_bytes = config_.limits.max_conversation_bytes -
                                    conversation->payload_bytes - text.size();
    auto tools = detail::ToolRegistryAccess::snapshot(tools_);
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto messages = std::vector<Message>{};
    messages.push_back(Message{
        .role = Role::user,
        .content = {TextBlock{.text = std::move(text)}},
    });
    auto route = std::make_shared<detail::TurnRoute>(
        turn_id, cancelled, commands_, conversation,
        detail::TurnRouteOptions{
            .tools = std::move(tools.entries),
            .max_tool_result_bytes = config_.limits.max_tool_result_bytes,
            .max_conversation_bytes = config_.limits.max_conversation_bytes,
            .max_tool_calls = config_.max_tool_calls_per_turn,
            .callbacks = std::move(callbacks),
            .validate_answer = std::move(response->validate),
            .response_tool_name = response->tool ? response->tool->name : std::string{},
        });
    auto request = detail::ModelRequest{
        .system_prompt = conversation->config.system_prompt,
        .history = conversation->messages,
        .messages = std::move(messages),
        .tools = std::move(tools.schemas),
        .response_tool = std::move(response->tool),
        .sampling = config_.sampling,
    };

    conversation->busy = true;
    pump_.add_route(route);
    commands_->push(detail::SendTurnCommand{
        .turn_id = turn_id,
        .request = std::move(request),
        .cancelled = std::move(cancelled),
        .max_exchange_bytes = max_exchange_bytes,
    });
    return route;
  }

  Config config_{};
  std::shared_ptr<detail::CommandQueue> commands_{};
  std::shared_ptr<detail::EventQueue> events_{};
  detail::PumpState pump_;
  ToolRegistry tools_{};
  std::jthread worker_{};
  std::uint64_t next_turn_id_{};
};

Result<Harness> Harness::Impl::start(Config config,
                                     std::unique_ptr<detail::ProviderAdapter> provider,
                                     std::unique_ptr<detail::Transport> transport,
                                     ToolRegistry tools,
                                     detail::WorkerEnvironment environment) {
  return detail::translate_worker_start_failure<Harness>(
      [config = std::move(config), provider = std::move(provider),
       transport = std::move(transport), tools = std::move(tools),
       environment = std::move(environment)]() mutable {
        return Harness{std::make_unique<Impl>(std::move(config), std::move(provider),
                                              std::move(transport), std::move(tools),
                                              std::move(environment))};
      });
}

Harness::Harness(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Harness::~Harness() = default;
Harness::Harness(Harness&&) noexcept = default;
Harness& Harness::operator=(Harness&&) noexcept = default;

Result<Harness> Harness::create(Config config, ToolRegistry tools) {
  if (auto status = detail::validate_config(config); !status) {
    return std::unexpected(std::move(status.error()));
  }
  auto provider = detail::make_provider_adapter(config.dialect);
  auto transport = std::make_unique<detail::CurlTransport>();
  if (auto status = transport->status(); !status) {
    return std::unexpected(std::move(status.error()));
  }
  const auto retry_jitter_seed = make_retry_jitter_seed(transport.get());
  return Impl::start(std::move(config), std::move(provider), std::move(transport),
                     std::move(tools),
                     detail::WorkerEnvironment{.retry_jitter_seed = retry_jitter_seed});
}

Status Harness::validate(const Config& config) {
  return detail::validate_config(config);
}

bool Harness::cancel(const TurnId turn_id) noexcept {
  if (impl_ == nullptr) {
    return false;
  }
  auto* const route = impl_->pump_.find_route(turn_id);
  return route != nullptr && route->cancel();
}

bool Harness::disconnect(const TurnId turn_id) noexcept {
  if (impl_ == nullptr) {
    return false;
  }
  auto* const route = impl_->pump_.find_route(turn_id);
  return route != nullptr && route->disconnect();
}

ToolRegistry& Harness::tools() noexcept {
  assert(impl_ != nullptr);
  return impl_->tools_;
}

const ToolRegistry& Harness::tools() const noexcept {
  assert(impl_ != nullptr);
  return impl_->tools_;
}

Result<Turn> Harness::send(Conversation& conversation, std::string user_message_text,
                           TurnCallbacks callbacks) {
  return send_turn(conversation, std::move(user_message_text), std::move(callbacks),
                   std::nullopt);
}

Result<Turn> Harness::send_structured(Conversation& conversation,
                                      std::string user_message_text,
                                      ResponseFormat format, TurnCallbacks callbacks) {
  return send_turn(conversation, std::move(user_message_text), std::move(callbacks),
                   std::move(format));
}

Result<Turn> Harness::send_turn(Conversation& conversation,
                                std::string user_message_text, TurnCallbacks callbacks,
                                std::optional<ResponseFormat> format) {
  if (impl_ == nullptr || conversation.impl_ == nullptr) {
    return std::unexpected(detail::make_error(
        ErrorCategory::invalid_state, "Harness and Conversation must both be active"));
  }
  auto route = impl_->send(conversation.impl_, std::move(user_message_text),
                           std::move(callbacks), std::move(format));
  if (!route) {
    return std::unexpected(std::move(route.error()));
  }
  return Turn{std::make_unique<Turn::Impl>(*route)};
}

Result<Completion> Harness::send_and_wait(Conversation& conversation,
                                          std::string user_message_text) {
  return wait_for_turn(conversation, std::move(user_message_text), std::nullopt);
}

Result<Completion> Harness::send_and_wait_structured(Conversation& conversation,
                                                     std::string user_message_text,
                                                     ResponseFormat format) {
  return wait_for_turn(conversation, std::move(user_message_text), std::move(format));
}

Result<Completion> Harness::wait_for_turn(Conversation& conversation,
                                          std::string user_message_text,
                                          std::optional<ResponseFormat> format) {
  if (impl_ != nullptr && impl_->pump_.updating()) {
    return std::unexpected(
        detail::make_error(ErrorCategory::invalid_state,
                           "send_and_wait cannot run from inside an update callback"));
  }
  // on_finished is guaranteed exactly once per accepted turn, so it alone decides
  // when this loop stops.
  std::optional<Result<Completion>> outcome;
  auto turn_result = send_turn(
      conversation, std::move(user_message_text),
      TurnCallbacks{
          .on_finished =
              [&outcome](Result<Completion> result) { outcome = std::move(result); },
      },
      std::move(format));
  if (!turn_result) {
    return std::unexpected(std::move(turn_result.error()));
  }
  // The wait pumps callbacks for every accepted turn, so another turn's callback
  // can throw straight through it while this turn is still running. Turn's
  // destructor only detaches, and the route keeps the on_finished closure that
  // writes into `outcome` on this stack frame, so an abandoned wait disconnects
  // the turn first. The turn keeps running and still commits its history.
  auto turn = std::move(*turn_result);
  try {
    while (!outcome) {
      static_cast<void>(update());
      if (!outcome) {
        static_cast<void>(impl_->events_->wait_for_data(std::chrono::milliseconds{10}));
      }
    }
  } catch (...) {
    static_cast<void>(turn.disconnect());
    throw;
  }
  return std::move(*outcome);
}

UpdateStats Harness::update(const UpdateOptions options) {
  return impl_ == nullptr ? UpdateStats{} : impl_->pump_.update(options);
}

namespace detail {

Result<Harness> HarnessTestAccess::create(Config config,
                                          std::unique_ptr<ProviderAdapter> provider,
                                          std::unique_ptr<Transport> transport,
                                          const std::uint64_t retry_jitter_seed,
                                          WorkerTimeSource time, ToolRegistry tools) {
  if (auto status = validate_config(config); !status) {
    return std::unexpected(std::move(status.error()));
  }
  if (!provider || !transport) {
    return std::unexpected(
        detail::make_error(ErrorCategory::invalid_config,
                           "provider and transport components must not be empty"));
  }
  return Harness::Impl::start(std::move(config), std::move(provider),
                              std::move(transport), std::move(tools),
                              WorkerEnvironment{.retry_jitter_seed = retry_jitter_seed,
                                                .time = std::move(time)});
}

} // namespace detail

} // namespace scry
