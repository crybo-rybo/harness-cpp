#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp {

/// Provider-neutral reason a model response stopped.
enum class FinishReason : std::uint8_t {
  /// The model completed normally.
  completed,
  /// The token limit or the model's context window cut the text short. A response cut
  /// before it was usable fails the turn with ErrorCategory::resource_limit instead.
  length,
  /// Internal to the loop. A Completion never carries this value; a response that
  /// requests tools starts a round, fails with max_tool_rounds, or, under
  /// ToolRoundLimitPolicy::complete, ends the turn as tool_round_limit.
  tool_use,
  /// The provider supplied no recognized finish reason.
  unknown,
  /// The response requested tools past Config::max_tool_rounds and
  /// Config::tool_round_limit is ToolRoundLimitPolicy::complete, so the turn
  /// committed the rounds that ran plus this response's text and dropped its
  /// tool calls into Completion::unexecuted_tool_calls.
  tool_round_limit,
};

/// Returns the enumerator's name, such as "length".
/// @param reason Reason to name.
/// @return A string with static lifetime; "unknown" for a value outside the enum.
[[nodiscard]] std::string_view to_string(FinishReason reason) noexcept;

/// Token usage reported by the provider for a completed turn.
///
/// `input_tokens` counts the whole input with either dialect, so
/// `input_tokens - cached_input_tokens - cache_write_input_tokens` is the part billed
/// at the ordinary input price.
struct Usage {
  /// Tokens consumed by provider input, including the two cache counts below.
  std::uint64_t input_tokens{};
  /// Tokens emitted by provider output.
  std::uint64_t output_tokens{};
  /// Input tokens the provider read from its prompt cache, which cost less.
  std::uint64_t cached_input_tokens{};
  /// Input tokens Claude wrote to its prompt cache, which cost more. Always zero for
  /// the OpenAI-compatible dialect. See Config::prompt_caching.
  std::uint64_t cache_write_input_tokens{};
};

/// Informational view of a tool invocation accepted by the agentic loop.
///
/// Callback arguments are borrowed for the duration of the callback. Copy any fields
/// that must outlive it. A call is reported once its result has been produced and
/// posted to the worker for resend; this does not confirm server receipt. A framework
/// failure that fails the whole turn instead, such as ErrorCategory::resource_limit
/// on the result, reports no ToolCall at all.
struct ToolCall {
  /// Turn that owns this call.
  TurnId turn_id{};
  /// Provider-assigned call identifier, unique within the turn.
  std::string id{};
  /// Registered tool name.
  std::string name{};
  /// Canonical JSON object passed to the tool handler, or `{}` when the model sent
  /// arguments no handler can be given; `error` then says why.
  schemacpp::Json arguments{};
  /// Canonical JSON result for this call. The model reads a string result as the text
  /// it holds, and any other result as this JSON.
  schemacpp::Json result{};
  /// True when the result is a tool error: the handler returned an error, threw,
  /// returned invalid JSON, the model requested an unknown tool or sent arguments that
  /// are not one JSON object, or the call was refused before its handler ran.
  bool is_error{false};
  /// The error the handler returned, when it returned one. Its `message` is the
  /// host-side diagnostic the model never sees. For a reflected tool whose
  /// arguments failed to decode, or failed a constraint or validator, its
  /// `issues` list each problem as data. A handler that threw a std::exception is
  /// reported here too, with its what() in `message` and
  /// schemacpp::ErrorStage::exception as `tool_stage`. Also holds the problem with
  /// arguments that are not one JSON object, repeat a key, or nest too deeply, for
  /// which no handler or on_tool_request ran. Empty for a successful call, a refusal,
  /// an unknown tool, a handler that threw anything else, and a handler result that
  /// was not JSON.
  std::optional<Error> error{};
  /// One-based tool round within the turn that issued this call.
  std::uint32_t round{};
  /// Zero-based position of this call in its round's batch, in provider order.
  std::uint32_t index{};
};

/// Final successful result of an accepted turn.
///
/// Harness::send() delivers a Result<Completion> by value to on_finished, so that
/// callback owns its argument and may move or copy fields that must outlive it. A
/// turn sent with a ResponseFormat also carries its validated answer in
/// `structured`.
struct Completion {
  /// Completed turn.
  TurnId turn_id{};
  /// Final assistant text. Empty for a turn sent with a ResponseFormat, whose reply is
  /// the answer in `structured`.
  std::string text{};
  /// Provider-neutral finish reason.
  FinishReason finish_reason{FinishReason::unknown};
  /// Provider-reported usage accumulated for the turn.
  Usage usage{};
  /// Total model-request attempts across the turn.
  std::uint32_t attempt_count{};
  /// Sanitized provider request identifier for the completion.
  std::string provider_request_id{};
  /// Tool rounds that ran before the final response. Each rejected answer of a turn
  /// sent with a ResponseFormat counts as one more.
  std::uint32_t tool_round_count{};
  /// Tool calls the model issued across those rounds, including unknown tools
  /// and calls whose handler failed.
  std::uint32_t tool_call_count{};
  /// Calls refused before their handler ran, by on_tool_request or by
  /// Config::max_tool_calls_per_turn. Every refusal is also counted by
  /// tool_call_count and reported to on_tool_call with is_error.
  std::uint32_t rejected_tool_call_count{};
  /// Tool calls the final response requested and the loop never dispatched, in
  /// provider order. Non-empty only when finish_reason is tool_round_limit. Their
  /// handlers never ran, so nothing they would have changed happened, and they are
  /// absent from committed history: the model asked and was not answered. Their
  /// size is bounded by ResourceLimits::max_conversation_bytes during the turn and
  /// is never charged to ResourceLimits::max_queued_event_bytes_per_turn.
  std::vector<ToolCallBlock> unexecuted_tool_calls{};
  /// The validated answer of a turn sent with a ResponseFormat, as a canonical JSON
  /// object. Empty for a turn sent without one. When engaged, finish_reason is
  /// completed.
  std::optional<schemacpp::Json> structured{};
  /// Answers the model gave across the turn, the accepted one included. Rejected
  /// answers use tool rounds but are absent from committed history. Zero for a turn
  /// sent without a ResponseFormat.
  std::uint32_t answer_attempt_count{};
};

/// A typed answer and the completion that carried it, returned by Harness::ask()
/// and delivered to the on_finished of Harness::send<Answer>().
///
/// @tparam Answer The reflected answer aggregate the turn was asked for.
template <typename Answer> struct Answered {
  /// The decoded answer.
  Answer value;
  /// The turn's completion; `completion.structured` holds the JSON `value` was
  /// decoded from, as the model sent it. Under coercing schemacpp::DecodeOptions it
  /// can hold a string where `value` holds a number, boolean, array, or object.
  Completion completion{};
};

/// Host-thread check of a candidate answer, run inside Harness::update().
///
/// It receives the model's reply as a canonical JSON object. Success accepts the
/// answer and completes the turn. An error rejects it: the model is told its
/// model_message and asked for a corrected object, which costs a tool round. An error
/// without a model_message, or a validator that throws, gives the model a fixed text.
using AnswerValidator = std::move_only_function<Status(const schemacpp::Json&)>;

/// Asks a turn to end with a JSON object of a given shape instead of free text.
///
/// The schema goes to the provider's structured outputs, which constrain the text of
/// the model's reply. The model can still call tools first. On an OpenAI-compatible
/// server a turn with registered tools makes one extra request, because some servers
/// stop calling tools when a request also carries a response format: the tool rounds
/// run without the format, and once the model replies without a tool call, that reply
/// is dropped and one more request asks for the answer. The dialect also repeats the
/// schema at the end of that request's last message, except for OpenAI's own service,
/// because some servers do not show it to the model. The history does not keep it.
/// harnesscpp::response_format<Answer>() builds one from a reflected type,
/// with a generated schema and a decoder, strict by default, as its validator.
struct ResponseFormat {
  /// Name OpenAI requires for the schema: 1 to 64 letters, digits, `_` or `-`.
  /// Anthropic has no use for it.
  std::string name{"answer"};
  /// Optional text that tells the model what the answer is for. Only the
  /// OpenAI-compatible dialect sends it; the schema's own descriptions reach every
  /// model.
  std::string description{};
  /// JSON Schema object describing the answer. Its property order reaches the model,
  /// which generally answers in that order.
  ///
  /// Claude accepts fewer keywords than JSON Schema has. A bound such as `minimum` is
  /// sent to it as a sentence in the description instead. A schema with an object whose
  /// keys are not listed, a value without a type, or a type that contains itself cannot
  /// be sent to it at all, so the turn is refused with ErrorCategory::invalid_argument.
  schemacpp::Json schema{};
  /// Optional check of each candidate answer on the host thread. Empty accepts
  /// any JSON object, since harness-cpp does not implement general JSON Schema
  /// validation.
  AnswerValidator validate{};
  /// Says that `schema` already keeps to what Claude's structured outputs and OpenAI's
  /// strict mode accept, as one generated with schemacpp::SchemaMode::strict does. It
  /// is then sent as it is. When false, harness-cpp rewrites what Claude would refuse
  /// and asks OpenAI for strict mode only if the schema qualifies.
  bool strict{false};
};

/// Limits one Harness::update() pump invocation.
struct UpdateOptions {
  /// Optional soft deadline checked between events and between callbacks.
  ///
  /// One callback or tool handler is never preempted and may overrun this budget.
  /// Every call makes one unit of progress before the budget is consulted: one
  /// queued event is ingested, and one callback is delivered when a deliverable
  /// one exists and max_callbacks permits. A small or already-expired budget
  /// therefore slows the pump rather than starving it.
  std::optional<std::chrono::microseconds> time_budget{};
  /// Maximum delivery units in this pump invocation. A tool dispatch, including its
  /// optional on_tool_call observer, counts as one unit. Zero prevents callbacks and
  /// tools but still allows terminal processing and history commits.
  std::size_t max_callbacks{std::numeric_limits<std::size_t>::max()};
};

/// Summary returned from Harness::update().
struct UpdateStats {
  /// Number of delivery units, including tool dispatches, during this invocation.
  std::size_t callbacks_delivered{};
  /// Number of events still queued after this invocation.
  std::size_t events_remaining{};
  /// Whether a time/callback budget was exhausted or a reentrant update was rejected.
  ///
  /// A rejected reentrant update delivers no callbacks and leaves queued events
  /// untouched, so callbacks_delivered is zero and this flag is true.
  bool budget_exhausted{false};
};

/// A tool call the loop is about to dispatch, offered to on_tool_request.
///
/// Everything here is borrowed for the duration of the callback: the context's
/// string views and the arguments name the live call block. Copy whatever must
/// outlive the call.
struct ToolRequest {
  /// Identity of the call, the same values its handler and observation carry.
  ToolCallContext context{};
  /// Canonical JSON object the handler would receive.
  const schemacpp::Json& arguments;
};

/// Refusal of a tool call, returned from on_tool_request.
///
/// The model receives {"error": model_message} as the call's result, flagged as a
/// tool error. A refusal does not fail the turn.
struct ToolRejection {
  /// Text the model is shown in place of a result. It is sent verbatim, so it
  /// carries whatever the host is willing to tell the model.
  std::string model_message{};
};

/// Callback for a coalesced fragment of streamed assistant text.
///
/// The string view is borrowed only for the callback invocation.
using TextDeltaCallback = std::move_only_function<void(std::string_view)>;

/// Callback observing a tool call after its result is posted to the worker.
using ToolCallCallback = std::move_only_function<void(const ToolCall&)>;

/// Callback admitting or refusing a tool call before its handler runs.
///
/// An empty optional admits the call; a ToolRejection refuses it.
using ToolAdmissionCallback =
    std::move_only_function<std::optional<ToolRejection>(const ToolRequest&)>;

/// Callbacks delivered on the Harness::update() thread for one turn.
///
/// Every member is optional; an empty member simply means no delivery of that kind.
/// Callbacks are supplied to Harness::send() and are attached from the moment the turn
/// is accepted, so no event can precede them. They are detached only by
/// Turn::disconnect() or Harness::disconnect(), which clears all of them at once and
/// lets the turn run on undelivered.
struct TurnCallbacks {
  /// Observes coalesced fragments of streamed assistant text. It never fires for a turn
  /// sent with a ResponseFormat: that text is the JSON of an answer not yet accepted.
  TextDeltaCallback on_text_delta{};
  /// Consulted once before each tool handler runs, after
  /// Config::max_tool_calls_per_turn has admitted the call and only when the requested
  /// tool is registered and its arguments are a usable JSON object.
  ///
  /// An empty callback admits everything. A returned ToolRejection skips the handler
  /// and gives the model {"error": model_message} with is_error, which reaches
  /// on_tool_call and the provider like any other result; the turn carries on and
  /// the refusal is counted by Completion::rejected_tool_call_count. A hook that
  /// throws is treated exactly like a handler that throws: the call is refused with
  /// the same fixed text and the turn continues. Refused calls run no handler and
  /// so can have no side effects.
  ///
  /// Cancelling the turn from inside this callback, by Turn::cancel() or
  /// Harness::cancel(), is honored before the handler runs even when the call is
  /// admitted: no handler runs, no result reaches the model, on_tool_call does not
  /// fire, and the turn ends as cancelled.
  ToolAdmissionCallback on_tool_request{};
  /// Observes tool calls after their results are posted to the worker.
  ///
  /// The ToolCall carries the canonical result sent to the model and its is_error
  /// flag, including for a handler that failed. It does not fire when a framework
  /// failure fails the turn instead of producing a result, for example when the
  /// result exceeds a configured byte limit, nor when the handler or the
  /// admission hook itself disconnected the turn. A refused call does fire it,
  /// carrying the refusal text as an error result.
  ToolCallCallback on_tool_call{};
  /// When non-empty, invoked once per accepted turn while the host keeps pumping,
  /// unless disconnected or discarded by Harness destruction.
  ///
  /// Delivery happens on the Harness::update() thread and carries the Completion on
  /// success, the terminal Error on failure, and on cancellation an Error whose
  /// category is ErrorCategory::cancelled and whose turn_id identifies the turn.
  /// Dropping the Turn handle does not suppress it. An empty callback is legal and
  /// requests no terminal delivery; the turn still terminates and commits or rolls back
  /// its Conversation as usual.
  std::move_only_function<void(Result<Completion>)> on_finished{};
};

/// Callbacks for a turn sent with Harness::send<Answer>().
///
/// These are TurnCallbacks without on_text_delta, and on_finished receives the decoded
/// answer beside its Completion, as Harness::ask<Answer>() returns it. The value
/// is the one the turn's validator accepted, so the host does not decode
/// Completion::structured itself, and the validators of `Answer`
/// (schemacpp::check and schemacpp::validator) do not run a second time after
/// the turn has committed.
///
/// @tparam Answer The reflected answer aggregate the turn was asked for.
template <typename Answer> struct AnswerCallbacks {
  /// Admits or refuses each tool call; see TurnCallbacks::on_tool_request.
  ToolAdmissionCallback on_tool_request{};
  /// Observes tool calls after their results are posted; see
  /// TurnCallbacks::on_tool_call.
  ToolCallCallback on_tool_call{};
  /// When non-empty, invoked once under the rules of TurnCallbacks::on_finished,
  /// with the answer and its Completion on success, and with the terminal Error on
  /// failure or cancellation.
  std::move_only_function<void(Result<Answered<Answer>>)> on_finished{};
};

} // namespace harnesscpp
