#include <algorithm>
#include <array>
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

static_assert(harnesscpp::version == "0.14.0");

constexpr std::size_t kibibyte = 1024;
constexpr harnesscpp::Config default_config{};
static_assert(default_config.dialect == harnesscpp::ProviderDialect::anthropic);
static_assert(default_config.limits.max_pending_turns == 64);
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
static_assert(!default_config.sampling.temperature.has_value());
static_assert(default_config.sampling.max_tokens == 1024);
static_assert(!default_config.sampling.seed.has_value());
static_assert(default_config.reasoning_mode ==
              harnesscpp::ReasoningMode::provider_default);
static_assert(default_config.retry.max_attempts == 3);
static_assert(default_config.retry.initial_backoff == std::chrono::milliseconds{250});
static_assert(default_config.retry.max_backoff == std::chrono::seconds{10});
static_assert(default_config.retry.max_elapsed == std::chrono::seconds{30});
static_assert(default_config.timeouts.connect == std::chrono::seconds{10});
static_assert(default_config.timeouts.idle == std::chrono::seconds{120});
static_assert(!default_config.timeouts.transfer.has_value());
static_assert(default_config.timeouts.shutdown == std::chrono::seconds{2});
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

static_assert(std::is_move_constructible_v<harnesscpp::Conversation>);
static_assert(!std::is_copy_constructible_v<harnesscpp::Conversation>);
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
static_assert(std::is_move_constructible_v<harnesscpp::UniqueFunction<void()>>);
static_assert(!std::is_copy_constructible_v<harnesscpp::UniqueFunction<void()>>);
static_assert(std::is_move_constructible_v<harnesscpp::ToolHandler>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ToolHandler>);
static_assert(std::is_move_constructible_v<harnesscpp::ContextualToolHandler>);
static_assert(!std::is_copy_constructible_v<harnesscpp::ContextualToolHandler>);

// Callbacks are move-only and every member is optional, so a default-constructed
// TurnCallbacks is a valid "observe nothing" turn.
static_assert(std::is_default_constructible_v<harnesscpp::TurnCallbacks>);
static_assert(std::is_move_constructible_v<harnesscpp::TurnCallbacks>);
static_assert(!std::is_copy_constructible_v<harnesscpp::TurnCallbacks>);

// The two add_dynamic() overloads are separated by the handler's arity alone, so
// each lambda shape has to reach exactly one of them. A converting constructor that
// did not constrain on invocability would make both of these ambiguous.
using PlainToolLambda =
    decltype([](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
      return input;
    });
using ContextualToolLambda =
    decltype([](const harnesscpp::ToolCallContext&,
                schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
      return input;
    });
static_assert(std::is_constructible_v<harnesscpp::ToolHandler, PlainToolLambda>);
static_assert(!std::is_constructible_v<harnesscpp::ToolHandler, ContextualToolLambda>);
static_assert(
    std::is_constructible_v<harnesscpp::ContextualToolHandler, ContextualToolLambda>);
static_assert(
    !std::is_constructible_v<harnesscpp::ContextualToolHandler, PlainToolLambda>);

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
  { registry.add(schemacpp::BoundTool<>{}) } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(std::vector<schemacpp::BoundTool<>>{})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(schemacpp::BoundTool<harnesscpp::ToolCallContext>{})
  } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(std::vector<schemacpp::BoundTool<harnesscpp::ToolCallContext>>{})
  } -> std::same_as<harnesscpp::Status>;
  { registry.add(schemacpp::ToolSet<>{}) } -> std::same_as<harnesscpp::Status>;
  {
    registry.add(schemacpp::ToolSet<harnesscpp::ToolCallContext>{})
  } -> std::same_as<harnesscpp::Status>;
});

// Pre-bound tools for an unrelated context type must not match add() or fall
// through to the owned-toolbox overload.
template <typename Arg>
concept registry_accepts_add = requires(harnesscpp::ToolRegistry& registry, Arg arg) {
  registry.add(std::move(arg));
};
static_assert(!registry_accepts_add<schemacpp::BoundTool<int>>);
static_assert(!registry_accepts_add<std::vector<schemacpp::BoundTool<int>>>);
static_assert(!registry_accepts_add<schemacpp::ToolSet<int>>);

// Pre-bound tools are adopted, never copied: an lvalue or a const one matches only
// the deleted overload that tells the caller to std::move it in.
template <typename Arg>
concept registry_accepts_add_lvalue =
    requires(harnesscpp::ToolRegistry& registry, Arg& arg) { registry.add(arg); };
static_assert(!registry_accepts_add_lvalue<schemacpp::BoundTool<>>);
static_assert(!registry_accepts_add_lvalue<const schemacpp::BoundTool<>>);
static_assert(!registry_accepts_add_lvalue<std::vector<schemacpp::BoundTool<>>>);
static_assert(!registry_accepts_add_lvalue<schemacpp::ToolSet<>>);
static_assert(
    !registry_accepts_add_lvalue<schemacpp::BoundTool<harnesscpp::ToolCallContext>>);
static_assert(!registry_accepts_add_lvalue<
              std::vector<schemacpp::BoundTool<harnesscpp::ToolCallContext>>>);
static_assert(
    !registry_accepts_add_lvalue<schemacpp::ToolSet<harnesscpp::ToolCallContext>>);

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

struct LvalueSink {
  void operator()(std::string_view) & {}
};
static_assert(std::is_constructible_v<harnesscpp::TextDeltaCallback, LvalueSink>);
static_assert(requires(harnesscpp::TurnCallbacks& callbacks) {
  callbacks.on_finished.reset();
});

bool move_only_callback_works() {
  bool callback_ran = false;
  harnesscpp::UniqueFunction<void()> source{
      [owned = std::make_unique<int>(7), &callback_ran] {
        callback_ran = *owned == 7;
      }};
  harnesscpp::UniqueFunction<void()> target;
  target = std::move(source);
  // UniqueFunction explicitly guarantees an empty, inspectable moved-from state.
  // NOLINTNEXTLINE(bugprone-use-after-move)
  if (source || !target) {
    return false;
  }

  auto moved = std::move(target);
  moved();
  moved.reset();
  if (!callback_ran || moved) {
    return false;
  }

  harnesscpp::UniqueFunction<int(int)> add_one{[](int value) { return value + 1; }};
  if (add_one(41) != 42) {
    return false;
  }

  try {
    moved();
  } catch (const std::bad_function_call&) {
    return true;
  }
  return false;
}

bool nonvoid_callable_in_void_signature_works() {
  std::string buffer;
  harnesscpp::UniqueFunction<void(std::string_view)> sink{
      [&buffer](std::string_view chunk) -> std::string& {
        return buffer.append(chunk);
      }};
  sink("hello ");
  sink("world");
  if (buffer != "hello world") {
    return false;
  }

  std::string via_callbacks;
  harnesscpp::TurnCallbacks callbacks{
      .on_text_delta = [&via_callbacks](std::string_view chunk) -> std::string& {
        return via_callbacks.append(chunk);
      },
  };
  callbacks.on_text_delta("delta");
  return via_callbacks == "delta";
}

struct Probe {
  void member() const {}
};

bool null_pointer_callables_are_empty() {
  const harnesscpp::UniqueFunction<void()> from_null_function{
      static_cast<void (*)()>(nullptr)};
  if (from_null_function) {
    return false;
  }

  const harnesscpp::UniqueFunction<void(const Probe&)> from_null_member{
      static_cast<void (Probe::*)() const>(nullptr)};
  if (from_null_member) {
    return false;
  }

  auto empty = harnesscpp::UniqueFunction<void()>{static_cast<void (*)()>(nullptr)};
  bool threw = false;
  try {
    empty();
  } catch (const std::bad_function_call&) {
    threw = true;
  }
  if (!threw) {
    return false;
  }

  harnesscpp::UniqueFunction<void(const Probe&)> live_member{&Probe::member};
  if (!live_member) {
    return false;
  }
  live_member(Probe{});

  harnesscpp::UniqueFunction<int()> live_function{+[] { return 7; }};
  return static_cast<bool>(live_function) && live_function() == 7;
}

bool moved_from_turn_handle_is_inert() {
  auto harness = harnesscpp::Harness::create(harnesscpp::Config{
      .base_url = "http://127.0.0.1:1",
      .api_key = "test-key",
      .model = "test-model",
  });
  auto conversation = harnesscpp::Conversation::create();
  if (!harness || !conversation) {
    return false;
  }
  auto turn = harness->send(*conversation, "hello");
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
  if (!other_conversation) {
    return false;
  }
  auto second = harness->send(*other_conversation, "world");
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

  // The runtime checks that live in their own functions, run in one pass so
  // main stays within the complexity limit as the list grows.
  constexpr std::array runtime_checks{
      &enumerators_have_names,           &errors_describe_themselves_in_one_line,
      &move_only_callback_works,         &nonvoid_callable_in_void_signature_works,
      &null_pointer_callables_are_empty, &moved_from_turn_handle_is_inert,
  };
  return std::ranges::all_of(runtime_checks, [](const auto check) { return check(); })
             ? 0
             : 1;
}
