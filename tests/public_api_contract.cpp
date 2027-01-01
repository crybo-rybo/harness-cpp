#include <chrono>
#include <concepts>
#include <cstddef>
#include <functional>
#include <harnesscpp/harnesscpp.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

// A host may persist these values, so each enumerator keeps its number and a new
// reason, such as the soft stop's tool_round_limit, is appended at the end.
static_assert(std::to_underlying(harnesscpp::FinishReason::completed) == 0);
static_assert(std::to_underlying(harnesscpp::FinishReason::length) == 1);
static_assert(std::to_underlying(harnesscpp::FinishReason::tool_use) == 2);
static_assert(std::to_underlying(harnesscpp::FinishReason::unknown) == 3);
static_assert(std::to_underlying(harnesscpp::FinishReason::tool_round_limit) == 4);
static_assert(std::to_underlying(harnesscpp::ErrorCategory::cancelled) == 11);
static_assert(std::to_underlying(harnesscpp::ErrorCategory::refused) == 12);

// TurnId::operator bool is explicit and constexpr: zero is invalid, nonzero names
// an accepted turn.
constexpr harnesscpp::TurnId unset_turn{};
constexpr harnesscpp::TurnId set_turn{42};
static_assert(!unset_turn);
static_assert(bool{set_turn});

static_assert(harnesscpp::version == "0.15.0");

constexpr std::size_t kibibyte = 1024;
// Existing positional initializers must keep each byte limit in its original slot.
constexpr harnesscpp::ResourceLimits legacy_limits{1, 2, 3, 4, 5, 6, 7};
static_assert(legacy_limits.max_pending_turns == 1 &&
              legacy_limits.max_sse_event_bytes == 2 &&
              legacy_limits.max_response_bytes == 3 &&
              legacy_limits.max_tool_arguments_bytes == 4 &&
              legacy_limits.max_tool_result_bytes == 5 &&
              legacy_limits.max_queued_event_bytes_per_turn == 6 &&
              legacy_limits.max_conversation_bytes == 7 &&
              legacy_limits.max_concurrent_requests == 4);
constexpr harnesscpp::Config default_config{};
static_assert(default_config.dialect == harnesscpp::ProviderDialect::anthropic);
static_assert(default_config.limits.max_pending_turns == 64);
static_assert(default_config.limits.max_concurrent_requests == 4);
static_assert(default_config.limits.max_sse_event_bytes == 256 * kibibyte);
static_assert(default_config.limits.max_response_bytes == 8 * kibibyte * kibibyte);
static_assert(default_config.limits.max_tool_arguments_bytes == kibibyte * kibibyte);
static_assert(default_config.limits.max_tool_result_bytes == 4 * kibibyte * kibibyte);
static_assert(default_config.limits.max_queued_event_bytes_per_turn ==
              2 * kibibyte * kibibyte);
static_assert(default_config.limits.max_conversation_bytes == 16 * kibibyte * kibibyte);
static_assert(default_config.max_tool_rounds == 8);
static_assert(default_config.tool_round_limit ==
              harnesscpp::ToolRoundLimitPolicy::fail);
static_assert(!default_config.max_tool_calls_per_turn.has_value());
static_assert(harnesscpp::SamplingConfig{.temperature = 0.5}.max_tokens ==
              default_config.sampling.max_tokens);
constexpr harnesscpp::SamplingOverrides inherited{};
static_assert(!inherited.temperature && !inherited.top_p && !inherited.max_tokens &&
              !inherited.seed);
static_assert(!default_config.sampling.temperature.has_value());
static_assert(default_config.sampling.max_tokens == 4096);
static_assert(!default_config.sampling.seed.has_value());
static_assert(default_config.reasoning_mode ==
              harnesscpp::ReasoningMode::provider_default);
static_assert(!default_config.prompt_caching);
// Keep the new flag after the previous last field for positional initializers.
static_assert(harnesscpp::Config{.defer_answer_format = false, .prompt_caching = true}
                  .prompt_caching);
// New usage counters append after input_tokens and output_tokens so positional
// Usage{in, out} keeps its meaning.
static_assert([] {
  constexpr harnesscpp::Usage usage{10, 20};
  return usage.input_tokens == 10 && usage.output_tokens == 20 &&
         usage.cached_input_tokens == 0 && usage.cache_write_input_tokens == 0;
}());
static_assert(default_config.retry.max_attempts == 3);
static_assert(default_config.retry.initial_backoff == std::chrono::milliseconds{250});
static_assert(default_config.retry.max_backoff == std::chrono::seconds{10});
static_assert(default_config.retry.max_elapsed == std::chrono::seconds{30});
static_assert(default_config.timeouts.connect == std::chrono::seconds{10});
static_assert(default_config.timeouts.idle == std::chrono::seconds{120});
static_assert(!default_config.timeouts.transfer.has_value());
static_assert(default_config.tls_verify_peer);
static_assert(default_config.ca_bundle_path.empty());
static_assert(default_config.proxy.empty());
static_assert(default_config.extra_headers.empty());
static_assert([] {
  harnesscpp::Config config{
      .base_url = "http://localhost:8080",
      .model = "local-model",
      .dialect = harnesscpp::ProviderDialect::openai_compatible,
  };
  return config.base_url == "http://localhost:8080" && config.model == "local-model" &&
         config.dialect == harnesscpp::ProviderDialect::openai_compatible;
}());

static_assert(std::is_move_constructible_v<harnesscpp::ConversationConfig>);
static_assert(std::is_move_assignable_v<harnesscpp::ConversationConfig>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ConversationConfig>);
static_assert(!std::is_copy_assignable_v<harnesscpp::ConversationConfig>);
static_assert(std::is_move_constructible_v<harnesscpp::Conversation>);
static_assert(!std::is_copy_constructible_v<harnesscpp::Conversation>);
static_assert(requires(harnesscpp::Conversation& conversation,
                       const harnesscpp::Conversation& unchanged) {
  { conversation.config() } -> std::same_as<harnesscpp::ConversationConfig&>;
  { unchanged.config() } -> std::same_as<const harnesscpp::ConversationConfig&>;
  { unchanged.turn_count() } noexcept -> std::same_as<std::size_t>;
  { unchanged.payload_bytes() } noexcept -> std::same_as<std::size_t>;
  { conversation.keep_last_turns(std::size_t{1}) } -> std::same_as<void>;
});
// A registry is a standalone value a host builds before any Harness exists, and
// hands to Harness::create() by move. Copying it would duplicate handlers.
static_assert(std::is_default_constructible_v<harnesscpp::ToolRegistry>);
static_assert(std::is_move_constructible_v<harnesscpp::ToolRegistry>);
static_assert(std::is_move_assignable_v<harnesscpp::ToolRegistry>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolRegistry>);
static_assert(!std::is_copy_assignable_v<harnesscpp::ToolRegistry>);
static_assert(std::is_move_constructible_v<harnesscpp::Turn>);
static_assert(std::is_move_assignable_v<harnesscpp::Turn>);
static_assert(std::is_nothrow_move_constructible_v<harnesscpp::Turn>);
static_assert(std::is_nothrow_move_assignable_v<harnesscpp::Turn>);
static_assert(!std::is_copy_constructible_v<harnesscpp::Turn>);
static_assert(!std::is_copy_assignable_v<harnesscpp::Turn>);
static_assert(std::is_move_constructible_v<harnesscpp::Harness>);
static_assert(!std::is_copy_constructible_v<harnesscpp::Harness>);
// Callbacks and handlers are the standard library's move-only wrapper.
static_assert(std::same_as<harnesscpp::TextDeltaCallback,
                           std::move_only_function<void(std::string_view)>>);
static_assert(
    std::same_as<
        harnesscpp::ToolHandler,
        std::move_only_function<harnesscpp::Result<schemacpp::Json>(schemacpp::Json)>>);
static_assert(
    std::same_as<harnesscpp::DeferredToolHandler,
                 std::move_only_function<
                     void(schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json>)>>);
static_assert(std::same_as<harnesscpp::ContextualDeferredToolHandler,
                           std::move_only_function<
                               void(const harnesscpp::ToolCallContext&, schemacpp::Json,
                                    harnesscpp::ToolReply<schemacpp::Json>)>>);

// ToolReply<T> is default-constructible and move-only for value, Json, and void types.
static_assert(std::is_default_constructible_v<harnesscpp::ToolReply<int>>);
static_assert(std::is_nothrow_move_constructible_v<harnesscpp::ToolReply<int>>);
static_assert(std::is_nothrow_move_assignable_v<harnesscpp::ToolReply<int>>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolReply<int>>);
static_assert(!std::is_copy_assignable_v<harnesscpp::ToolReply<int>>);
static_assert(std::is_default_constructible_v<harnesscpp::ToolReply<void>>);
static_assert(std::is_nothrow_move_constructible_v<harnesscpp::ToolReply<void>>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolReply<void>>);
static_assert(std::is_default_constructible_v<harnesscpp::ToolReply<schemacpp::Json>>);
static_assert(
    std::is_nothrow_move_constructible_v<harnesscpp::ToolReply<schemacpp::Json>>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolReply<schemacpp::Json>>);

// Callbacks are move-only and every member is optional, so a default-constructed
// TurnCallbacks is a valid "observe nothing" turn.
static_assert(std::is_default_constructible_v<harnesscpp::TurnCallbacks>);
static_assert(std::is_move_constructible_v<harnesscpp::TurnCallbacks>);
static_assert(!std::is_copy_constructible_v<harnesscpp::TurnCallbacks>);

// The two add_dynamic() overloads are separated by the handler's arity alone, so
// each lambda shape has to reach exactly one of them.
template <typename Handler>
concept registry_accepts_dynamic =
    requires(harnesscpp::ToolRegistry& registry, Handler handler) {
      registry.add_dynamic(harnesscpp::ToolDefinition{}, std::move(handler));
    };
static_assert(registry_accepts_dynamic<
              decltype([](schemacpp::Json input)
                           -> harnesscpp::Result<schemacpp::Json> { return input; })>);
static_assert(registry_accepts_dynamic<
              decltype([](const harnesscpp::ToolCallContext&, schemacpp::Json input)
                           -> harnesscpp::Result<schemacpp::Json> { return input; })>);
static_assert(!registry_accepts_dynamic<decltype([] {})>);

// The two add_deferred_dynamic() overloads are also separated by arity alone.
template <typename Handler>
concept registry_accepts_deferred_dynamic =
    requires(harnesscpp::ToolRegistry& registry, Handler handler) {
      registry.add_deferred_dynamic(harnesscpp::ToolDefinition{}, std::move(handler));
    };
static_assert(
    registry_accepts_deferred_dynamic<
        decltype([](schemacpp::Json, harnesscpp::ToolReply<schemacpp::Json>) {})>);
static_assert(registry_accepts_deferred_dynamic<
              decltype([](const harnesscpp::ToolCallContext&, schemacpp::Json,
                          harnesscpp::ToolReply<schemacpp::Json>) {})>);
static_assert(!registry_accepts_deferred_dynamic<decltype([] {})>);

// A typed turn has no text to stream, so its callbacks offer no place for it.
template <typename Callbacks>
concept streams_text = requires(Callbacks callbacks) { callbacks.on_text_delta; };
static_assert(streams_text<harnesscpp::TurnCallbacks>);
static_assert(!streams_text<harnesscpp::AnswerCallbacks<harnesscpp::ToolMetadata>>);

static_assert(std::is_move_constructible_v<harnesscpp::ResponseFormat>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ResponseFormat>);

// Typed sends take optional callbacks and decode options, as plain ones take
// optional callbacks.
namespace contract {
struct Verdict {
  bool supported{};
};

[[= schemacpp::tool{"Echo a flag"}]] inline bool echo(bool flag) { return flag; }

struct Toolbox {
  [[= schemacpp::tool{"Echo a flag"}]] bool echo(bool flag) const { return flag; }
};
bool default_tool_reply_is_inert() {
  harnesscpp::ToolReply<int> typed;
  harnesscpp::ToolReply<void> empty;
  harnesscpp::ToolReply<schemacpp::Json> raw;
  return !typed.cancelled() && !typed.stop_token().stop_possible() &&
         !typed.complete(1) && !typed.fail("no") && !empty.complete() &&
         !raw.complete(schemacpp::Json{.text = "{}"});
}

} // namespace contract
static_assert(requires(harnesscpp::Harness& harness,
                       harnesscpp::Conversation& conversation,
                       harnesscpp::ToolRegistry& registry,
                       std::shared_ptr<contract::Toolbox> shared_toolbox) {
  {
    harnesscpp::response_format<contract::Verdict>()
  } -> std::same_as<harnesscpp::ResponseFormat>;
  {
    harnesscpp::response_format<contract::Verdict>(schemacpp::DecodeOptions{})
  } -> std::same_as<harnesscpp::ResponseFormat>;
  {
    harnesscpp::response_format<contract::Verdict>({.coerce_scalars = true})
  } -> std::same_as<harnesscpp::ResponseFormat>;
  {
    harness.send_structured(conversation, std::string{}, harnesscpp::ResponseFormat{},
                            harnesscpp::TurnCallbacks{})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Turn>>;
  {
    harness.send<contract::Verdict>(conversation, std::string{})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Turn>>;
  {
    harness.send<contract::Verdict>(conversation, std::string{}, {})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Turn>>;
  {
    harness.send<contract::Verdict>(conversation, std::string{}, {},
                                    {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Turn>>;
  {
    harness.ask<contract::Verdict>(conversation, std::string{})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Answered<contract::Verdict>>>;
  {
    harness.ask<contract::Verdict>(conversation, std::string{},
                                   {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Answered<contract::Verdict>>>;
  {
    registry.add<contract::Verdict>(harnesscpp::ToolMetadata{},
                                    [](contract::Verdict) {})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add<contract::Verdict>(harnesscpp::ToolMetadata{},
                                    [](contract::Verdict) {}, {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Status>;
  { registry.add<^^contract::echo>() } -> std::same_as<harnesscpp::Status>;
  {
    registry.add<^^contract::echo>({.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Status>;
  { registry.add(shared_toolbox) } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(shared_toolbox, {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Status>;
  { registry.add(contract::Toolbox{}) } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(contract::Toolbox{}, {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(schemacpp::BoundTool<>{},
                 std::vector<schemacpp::BoundTool<harnesscpp::ToolCallContext>>{},
                 schemacpp::ToolSet<>{})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add_deferred<contract::Verdict>(
        harnesscpp::ToolMetadata{},
        [](contract::Verdict, harnesscpp::ToolReply<contract::Verdict>) {})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add_deferred<contract::Verdict, schemacpp::SchemaMode::strict>(
        harnesscpp::ToolMetadata{},
        [](const harnesscpp::ToolCallContext&, contract::Verdict,
           harnesscpp::ToolReply<void>) {},
        {.coerce_scalars = true})
  } -> std::same_as<harnesscpp::Status>;
});

static_assert(requires(harnesscpp::ToolReply<contract::Verdict>& typed_reply,
                       harnesscpp::ToolReply<schemacpp::Json>& json_reply,
                       harnesscpp::ToolReply<void>& void_reply) {
  { typed_reply.complete(contract::Verdict{.supported = true}) } -> std::same_as<bool>;
  { typed_reply.fail("reason") } -> std::same_as<bool>;
  { typed_reply.fail("reason", "host detail") } -> std::same_as<bool>;
  { typed_reply.fail(harnesscpp::Error{}) } -> std::same_as<bool>;
  { typed_reply.cancelled() } noexcept -> std::same_as<bool>;
  { typed_reply.stop_token() } noexcept -> std::same_as<std::stop_token>;
  { json_reply.complete(schemacpp::Json{.text = "{}"}) } -> std::same_as<bool>;
  { void_reply.complete() } -> std::same_as<bool>;
});

// add() adopts any mix of pre-bound tools, vectors of them and ToolSets, for no
// context or ToolCallContext, and never copies one: an lvalue (`T&` below) or a const
// argument is refused. tests/tools/diagnostic_tests.cpp covers later positions.
template <typename... Sources>
concept registry_adopts =
    requires(harnesscpp::ToolRegistry& registry, Sources&&... sources) {
      registry.add(std::forward<Sources>(sources)...);
    };
template <typename Context> using Tool = schemacpp::BoundTool<Context>;
template <typename Context> using Tools = std::vector<schemacpp::BoundTool<Context>>;
template <typename Context> using ToolSet = schemacpp::ToolSet<Context>;
using CallContext = harnesscpp::ToolCallContext;

static_assert(registry_adopts<Tool<void>>);
static_assert(registry_adopts<Tools<void>>);
static_assert(registry_adopts<ToolSet<void>>);
static_assert(registry_adopts<Tool<CallContext>>);
static_assert(registry_adopts<Tools<CallContext>>);
static_assert(registry_adopts<ToolSet<CallContext>>);
static_assert(registry_adopts<ToolSet<CallContext>, Tool<void>, Tools<CallContext>,
                              ToolSet<void>, Tools<void>, Tool<CallContext>>);
static_assert(!registry_adopts<>);
static_assert(!registry_adopts<Tool<void>&>);
static_assert(!registry_adopts<const Tool<void>>);
static_assert(!registry_adopts<Tools<CallContext>&>);
static_assert(!registry_adopts<ToolSet<CallContext>&>);
static_assert(!registry_adopts<Tool<int>>);
static_assert(!registry_adopts<Tools<int>>);
static_assert(!registry_adopts<ToolSet<int>>);

// The structured sends have their own names, so `{}` as the third argument of
// send() names the callbacks and is not ambiguous.
static_assert(requires(harnesscpp::Harness& harness,
                       harnesscpp::Conversation& conversation) {
  {
    harness.send(conversation, std::string{}, {})
  } -> std::same_as<harnesscpp::Result<harnesscpp::Turn>>;
});

namespace {

bool enumerators_have_names() {
  return to_string(harnesscpp::ErrorCategory::invalid_config) == "invalid_config" &&
         to_string(harnesscpp::ErrorCategory::refused) == "refused" &&
         to_string(static_cast<harnesscpp::ErrorCategory>(200)) == "unknown" &&
         to_string(harnesscpp::FinishReason::completed) == "completed" &&
         to_string(harnesscpp::FinishReason::tool_round_limit) == "tool_round_limit" &&
         to_string(static_cast<harnesscpp::FinishReason>(200)) == "unknown";
}

bool errors_describe_themselves_in_one_line() {
  const harnesscpp::Error full{
      .category = harnesscpp::ErrorCategory::protocol,
      .http_status = 404,
      .message = "provider rejected the request",
      .provider_detail = "openai:not_found_error",
      .provider_message = "model \"x\" not found",
      .provider_request_id = "req_1",
  };
  const harnesscpp::Error partial{
      .category = harnesscpp::ErrorCategory::tool,
      .message = "$.a is required\n$.b is required",
      .provider_request_id = "req_2",
  };
  const harnesscpp::Error messy{
      .category = harnesscpp::ErrorCategory::protocol,
      .message = "line one\r\nline two\x1b[31m\x7f\xC2\x9B caf\xC3\xA9",
  };
  return describe(full) ==
             "protocol: provider rejected the request (HTTP 404, "
             "openai:not_found_error, request req_1): model \"x\" not found" &&
         describe(partial) == "tool: $.a is required $.b is required (request req_2)" &&
         describe(messy) == "protocol: line one line two[31m caf\xC3\xA9" &&
         describe(harnesscpp::Error{.category = harnesscpp::ErrorCategory::busy}) ==
             "busy";
}

bool moved_from_turn_handle_is_inert() {
  auto harness = harnesscpp::Harness::create(harnesscpp::Config{
      .base_url = "http://127.0.0.1:1",
      .api_key = "test-key",
      .model = "test-model",
  });
  if (!harness) {
    return false;
  }
  auto conversation = harnesscpp::Conversation::create();
  auto turn = harness->send(conversation, "hello");
  if (!turn) {
    return false;
  }
  const auto original_id = turn->id();
  if (!original_id) {
    return false;
  }

  harnesscpp::Turn moved{std::move(*turn)};
  // NOLINTNEXTLINE(bugprone-use-after-move)
  if (turn->id() || !turn->finished() || turn->cancel() || turn->disconnect()) {
    return false;
  }
  if (moved.id() != original_id) {
    return false;
  }

  // Self-move assignment leaves the live handle intact; move-assigning into a
  // second handle transfers ownership and leaves the source inert.
  auto& self = moved;
  moved = std::move(self);
  if (moved.id() != original_id) {
    return false;
  }

  auto other_conversation = harnesscpp::Conversation::create();
  auto second = harness->send(other_conversation, "world");
  if (!second) {
    return false;
  }
  const auto second_id = second->id();
  moved = std::move(*second);
  // NOLINTNEXTLINE(bugprone-use-after-move)
  if (second->id() || !second->finished() || second->cancel() || second->disconnect()) {
    return false;
  }
  return moved.id() == second_id && moved.disconnect() && !moved.disconnect() &&
         moved.cancel();
}

bool default_tool_reply_is_inert() {
  harnesscpp::ToolReply<int> typed;
  harnesscpp::ToolReply<void> empty;
  harnesscpp::ToolReply<schemacpp::Json> raw;
  return !typed.cancelled() && !typed.stop_token().stop_possible() &&
         !typed.complete(1) && !typed.fail("no") && !empty.complete() &&
         !raw.complete(schemacpp::Json{.text = "{}"});
}

} // namespace

int main() {
  const auto refusal = harnesscpp::tool_error("north or south only");
  if (refusal.category != harnesscpp::ErrorCategory::tool ||
      refusal.model_message != "north or south only" ||
      refusal.message != "north or south only") {
    return 1;
  }
  const auto split =
      harnesscpp::tool_error("north or south only", "rejected move west");
  if (split.model_message != "north or south only" ||
      split.message != "rejected move west") {
    return 1;
  }
  const auto forwarded = harnesscpp::tool_error(schemacpp::Error{
      .message = "$.bed has no row in beds",
      .model_message = "$.bed must be a known bed",
      .issues = {{.kind = schemacpp::IssueKind::failed_check,
                  .path = {std::string{"bed"}},
                  .reason = "must be a known bed"}},
  });
  if (forwarded.category != harnesscpp::ErrorCategory::tool ||
      forwarded.message != "$.bed has no row in beds" ||
      forwarded.model_message != "$.bed must be a known bed" ||
      forwarded.issues.size() != 1) {
    return 1;
  }

  return enumerators_have_names() && errors_describe_themselves_in_one_line() &&
                 moved_from_turn_handle_is_inert() && default_tool_reply_is_inert()
             ? 0
             : 1;
}
