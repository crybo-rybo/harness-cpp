#include "core/provider.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "kernel/retry.hpp"
#include "kernel/transport/curl_transport.hpp"
#include "runtime/config.hpp"
#include "runtime/pump.hpp"
#include "runtime/tool_registry_impl.hpp"
#include "runtime/turn_impl.hpp"
#include "runtime/worker.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <harnesscpp/harness.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace harnesscpp {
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

// A typed turn's answer format, validated and frozen for the request, and the
// validator its route runs.
struct PreparedResponse {
  std::shared_ptr<const detail::AnswerFormat> format{};
  AnswerValidator validate{};
};

// The names OpenAI accepts for a response format.
[[nodiscard]] bool valid_format_name(const std::string_view name) noexcept {
  return !name.empty() && name.size() <= 64 &&
         std::ranges::all_of(name, [](const char character) {
           return (character >= 'a' && character <= 'z') ||
                  (character >= 'A' && character <= 'Z') ||
                  (character >= '0' && character <= '9') || character == '_' ||
                  character == '-';
         });
}

[[nodiscard]] Result<PreparedResponse>
prepare_response(std::optional<ResponseFormat> requested,
                 const detail::ProviderAdapter& provider,
                 const bool defer_answer_format) {
  if (!requested) {
    return PreparedResponse{};
  }
  if (!valid_format_name(requested->name)) {
    return std::unexpected(detail::make_error(
        ErrorCategory::invalid_argument,
        "response format name must be 1 to 64 letters, digits, '_' or '-'"));
  }
  return detail::compact_schema(requested->schema.text, "response format schema")
      .and_then([&](const schemacpp::Json& schema) -> Result<detail::AnswerFormat> {
        const auto view = schemacpp::JsonView::parse(schema.text);
        if (!view || !detail::schema_describes_object(*view)) {
          return std::unexpected(detail::make_error(
              ErrorCategory::invalid_argument,
              "response format schema root must describe a JSON object"));
        }
        return provider.answer_format(schema, requested->strict);
      })
      .transform([&requested, defer_answer_format](detail::AnswerFormat format) {
        if (defer_answer_format) {
          format.beside_tools = false;
        }
        format.name = std::move(requested->name);
        format.description = std::move(requested->description);
        return PreparedResponse{
            .format = std::make_shared<const detail::AnswerFormat>(std::move(format)),
            .validate = std::move(requested->validate),
        };
      });
}

} // namespace

class Harness::Impl final {
public:
  Impl(Config config, std::shared_ptr<const detail::ProviderAdapter> provider,
       std::shared_ptr<detail::CurlTransport> transport, ToolRegistry tools,
       const std::uint64_t retry_jitter_seed)
      : config_(std::move(config)), provider_(std::move(provider)),
        commands_(std::make_shared<detail::CommandQueue>(transport)),
        events_(std::make_shared<detail::EventQueue>()), pump_(events_),
        tools_(std::move(tools)),
        worker_([config = config_, provider = provider_,
                 transport = std::move(transport), commands = commands_,
                 events = events_,
                 retry_jitter_seed](const std::stop_token& stopped) mutable {
          detail::WorkerActor actor{std::move(config),    std::move(provider),
                                    std::move(transport), std::move(commands),
                                    std::move(events),    retry_jitter_seed};
          actor.run(stopped);
        }) {
    // An adopted registry that was already moved from would otherwise leave
    // tools() permanently unusable; give this Harness an empty active one.
    detail::ToolRegistryAccess::ensure_active(tools_);
  }

  ~Impl() {
    events_->close_deferred();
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
    auto& settings = conversation->config;
    if (settings.tools && !detail::ToolRegistryAccess::active(*settings.tools)) {
      return std::unexpected(detail::make_error(
          ErrorCategory::invalid_state, "Conversation ToolRegistry is not active"));
    }
    if (auto status = detail::validate_conversation(settings, config_); !status) {
      return std::unexpected(std::move(status.error()));
    }
    auto& registry = settings.tools ? *settings.tools : tools_;
    auto response =
        prepare_response(std::move(format), *provider_, config_.defer_answer_format);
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
    const auto payload_bytes = conversation->payload_bytes();
    if (payload_bytes > config_.limits.max_conversation_bytes ||
        text.size() > config_.limits.max_conversation_bytes - payload_bytes) {
      return std::unexpected(
          detail::make_error(ErrorCategory::resource_limit,
                             "user message exceeds the Conversation byte limit"));
    }
    // Bound the scan by the conversation budget before queuing the turn.
    if (!schemacpp::is_valid_utf8(text)) {
      return std::unexpected(detail::make_error(ErrorCategory::invalid_argument,
                                                "user message must be valid UTF-8"));
    }
    if (next_turn_id_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(detail::make_error(
          ErrorCategory::invalid_state, "Harness exhausted its Turn identifiers"));
    }

    const auto turn_id = TurnId{.value = ++next_turn_id_};
    const auto max_exchange_bytes =
        config_.limits.max_conversation_bytes - payload_bytes - text.size();
    auto tools = detail::ToolRegistryAccess::snapshot(registry);
    auto messages = std::vector<Message>{};
    messages.push_back(Message{
        .role = Role::user,
        .content = {TextBlock{.text = std::move(text)}},
    });
    auto route = std::make_shared<detail::TurnRoute>(
        turn_id, commands_, conversation,
        detail::TurnRouteOptions{
            .tools = std::move(tools.entries),
            .max_tool_result_bytes = config_.limits.max_tool_result_bytes,
            .max_conversation_bytes = config_.limits.max_conversation_bytes,
            .max_deferred_error_bytes = config_.limits.max_queued_event_bytes_per_turn -
                                        detail::terminal_event_reserve,
            .max_tool_calls = config_.max_tool_calls_per_turn,
            .callbacks = std::move(callbacks),
            .validate_answer = std::move(response->validate),
            .events = events_,
        });
    auto request = detail::ModelRequest{
        .system_prompt = settings.system_prompt,
        .history = conversation->messages,
        .messages = std::move(messages),
        .tools = std::move(tools.schemas),
        .answer_format = std::move(response->format),
        .model = settings.model.value_or(config_.model),
        .sampling = settings.sampling
                        ? detail::merge_sampling(config_.sampling, *settings.sampling)
                        : config_.sampling,
    };

    conversation->busy = true;
    pump_.add_route(route);
    commands_->push(detail::SendTurnCommand{
        .turn_id = turn_id,
        .request = std::move(request),
        .max_exchange_bytes = max_exchange_bytes,
    });
    return route;
  }

  Config config_{};
  std::shared_ptr<const detail::ProviderAdapter> provider_{};
  std::shared_ptr<detail::CommandQueue> commands_{};
  std::shared_ptr<detail::EventQueue> events_{};
  detail::PumpState pump_;
  ToolRegistry tools_{};
  std::jthread worker_{};
  std::uint64_t next_turn_id_{};
};

Harness::Harness(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Harness::~Harness() {
  // Detach impl_ before ~Impl() notifies any pending deferred stop callbacks, so a
  // callback that touches this Harness sees an inactive handle and cannot dispatch
  // pending work or callbacks during destruction.
  auto previous = std::move(impl_);
}

Harness::Harness(Harness&&) noexcept = default;

Harness& Harness::operator=(Harness&& other) noexcept {
  if (this != &other) {
    // Tear down the retiring runtime while this Harness is inactive so its stop
    // callbacks cannot reach the replacement's turns (which may share TurnId values).
    {
      auto previous = std::move(impl_);
    }
    impl_ = std::move(other.impl_);
  }
  return *this;
}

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
  return detail::translate_worker_start_failure<Harness>([&] {
    return Harness{std::make_unique<Impl>(std::move(config), std::move(provider),
                                          std::move(transport), std::move(tools),
                                          retry_jitter_seed)};
  });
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
  // on_finished runs exactly once for each accepted turn, unless a callback or tool
  // disconnects the turn.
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
    while (true) {
      static_cast<void>(update());
      if (outcome) {
        return std::move(*outcome);
      }
      const auto* const route = impl_->pump_.find_route(turn.id());
      if (route == nullptr || route->disconnected()) {
        return std::unexpected(Error{
            .category = ErrorCategory::invalid_state,
            .message = "the turn was disconnected during the wait, so its outcome is "
                       "not reported",
            .turn_id = turn.id(),
        });
      }
      impl_->events_->wait_for_data();
    }
  } catch (...) {
    static_cast<void>(turn.disconnect());
    throw;
  }
}

UpdateStats Harness::update(const UpdateOptions options) {
  return impl_ == nullptr ? UpdateStats{} : impl_->pump_.update(options);
}

} // namespace harnesscpp
