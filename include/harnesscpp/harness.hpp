#pragma once

#include <harnesscpp/config.hpp>
#include <harnesscpp/conversation.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/events.hpp>
#include <harnesscpp/response_format.hpp>
#include <harnesscpp/tool_registry.hpp>
#include <harnesscpp/turn.hpp>
#include <harnesscpp/turn_id.hpp>
#include <memory>
#include <optional>
#include <schemacpp/decode_options.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp {

/// Configured runtime that owns tools, network state, worker I/O, and callback
/// delivery.
///
/// A Harness never owns the host's main loop. Asynchronous work progresses on its
/// worker while the host periodically calls update() to deliver application-facing
/// activity.
///
/// Turns of different Conversations run at the same time, so a slow answer or a retry
/// in one does not hold up another. An ordinary tool handler runs inside update() and
/// delays the callbacks of all turns until it returns; register a slow tool with
/// ToolRegistry::add_deferred() or ToolRegistry::add_deferred_dynamic() so it can
/// finish off-thread or on a later frame without blocking update(). The callbacks of
/// one turn arrive in order and its outcome comes last. There is no order between
/// turns: one that was sent later can finish first.
///
/// Use the Harness and its associated handles from one host thread; concurrent
/// application access is not internally synchronized.
class Harness final {
public:
  /// Validates configuration, takes ownership of a tool registry, and starts a
  /// Harness-owned worker.
  ///
  /// Tools registered before create() are visible to the first turn; the moved-from
  /// registry variable is inactive afterwards, and further registration goes through
  /// tools().
  /// @param config Provider, retry, timeout, and resource configuration.
  /// @param tools Registry to adopt. Defaults to an empty one.
  /// @return A Harness, or a configuration, libcurl startup, or worker-start error.
  [[nodiscard]] static Result<Harness> create(Config config, ToolRegistry tools = {});

  /// Runs exactly the configuration checks create() runs, without initializing
  /// libcurl or starting a worker.
  ///
  /// This lets a settings dialog report a bad configuration before paying for a
  /// Harness. Success here does not guarantee create() succeeds: create() can still
  /// fail for runtime reasons such as libcurl initialization or thread start.
  /// @param config Configuration to check.
  /// @return Success, or ErrorCategory::invalid_config describing the first problem.
  [[nodiscard]] static Status validate(const Config& config);

  /// Cancels outstanding work, stops harness-cpp-owned I/O, and joins the worker.
  ///
  /// A request in flight is abandoned without waiting for the server. Undelivered
  /// callbacks and queued tool calls are discarded once destruction begins. Any
  /// pending ToolReply<T>::stop_token() callbacks are notified after the worker has
  /// joined, pending work has been discarded, Conversation::busy() has cleared,
  /// Turn::finished() reports true, and this Harness is inactive — and before
  /// callback or tool captures are destroyed.
  ~Harness();

  /// Moves ownership of the worker and all Harness state.
  Harness(Harness&&) noexcept;

  /// Replaces this Harness with another moved Harness.
  /// @return This Harness.
  Harness& operator=(Harness&&) noexcept;

  /// Harnesses are not copyable.
  Harness(const Harness&) = delete;

  /// Harnesses are not copy-assignable.
  Harness& operator=(const Harness&) = delete;

  /// Returns the Harness-owned additive tool registry, offered in every Conversation
  /// that has none of its own; see ConversationConfig::tools.
  ///
  /// Must not be called on a moved-from Harness.
  /// @return Mutable registry for future turns.
  [[nodiscard]] ToolRegistry& tools() noexcept;

  /// Returns the Harness-owned additive tool registry.
  ///
  /// Must not be called on a moved-from Harness.
  /// @return Read-only registry view.
  [[nodiscard]] const ToolRegistry& tools() const noexcept;

  /// Accepts an asynchronous user turn.
  ///
  /// The call validates admission synchronously, snapshots the Conversation's
  /// configuration and the current tool registrations, and returns without waiting for
  /// network I/O. The host must call update() to execute app-thread tools and deliver
  /// callbacks.
  ///
  /// Callbacks are attached infallibly and atomically as the turn is accepted, so no
  /// event can precede them and there is no later registration or replay step. When
  /// TurnCallbacks::on_finished is non-empty, an accepted turn invokes it exactly once
  /// while the host keeps pumping, unless callbacks are disconnected or this Harness
  /// is destroyed first; see ~Harness().
  /// @param conversation Conversation that receives the exchange on successful
  /// completion.
  /// @param user_message UTF-8 user text appended transactionally if the turn
  /// succeeds.
  /// @param callbacks Optional per-turn observers delivered inside update().
  /// @return A controllable Turn handle, or an immediate admission error, including
  /// ErrorCategory::invalid_argument for text that is not UTF-8 and for a
  /// ConversationConfig whose model or sampling this Harness cannot use.
  [[nodiscard]] Result<Turn> send(Conversation& conversation, std::string user_message,
                                  TurnCallbacks callbacks = {});

  /// Accepts an asynchronous user turn that must end with a structured answer.
  ///
  /// Behaves as send() does, and additionally constrains the model's reply to the
  /// format's schema. The turn completes when the model replies with a JSON object that
  /// passes ResponseFormat::validate on the host thread; Completion::structured then
  /// holds it as canonical JSON, and Completion::text is empty. The model can call
  /// tools first, exactly as in send(). A rejected answer goes back to the model with
  /// the reason and the schema, and costs a tool round. Without an accepted answer when
  /// Config::max_tool_rounds is spent, the turn fails with
  /// ErrorCategory::max_tool_rounds whatever Config::tool_round_limit says.
  /// TurnCallbacks::on_text_delta never fires.
  ///
  /// It has its own name, rather than being another send() overload, so that
  /// `send(conversation, text, {})` keeps meaning "no callbacks".
  /// @param conversation Conversation that receives the exchange on successful
  /// completion.
  /// @param user_message User text appended transactionally if the turn succeeds.
  /// @param format Answer schema and validator for this turn.
  /// @param callbacks Optional per-turn observers delivered inside update().
  /// @return A controllable Turn handle, or an immediate admission error, including
  /// ErrorCategory::invalid_argument for a format whose name OpenAI would refuse, or
  /// whose schema is not a JSON object or cannot be sent to the provider; see
  /// ResponseFormat::schema.
  [[nodiscard]] Result<Turn> send_structured(Conversation& conversation,
                                             std::string user_message,
                                             ResponseFormat format,
                                             TurnCallbacks callbacks = {});

  /// Accepts an asynchronous user turn that must end with an `Answer`.
  ///
  /// This is the main-loop form of ask<Answer>(). The turn runs as
  /// send_structured() with harnesscpp::response_format<Answer, Mode>(options) runs it:
  /// the answer's schema is generated from `Answer`, and each candidate answer
  /// is decoded on the host thread under `options` (strict by default; `options`
  /// never changes the generated schema). AnswerCallbacks::on_finished then
  /// receives the accepted value beside its Completion, so the host does not
  /// decode Completion::structured, and the validators of `Answer`
  /// (schemacpp::check and schemacpp::validator) run once for each candidate and
  /// never again after the turn has committed.
  ///
  /// `Answer` cannot be deduced, so a call without it is always the plain send().
  /// To receive the answer as JSON only, pass harnesscpp::response_format<Answer,
  /// Mode>(options) to send_structured().
  /// @tparam Answer Reflected answer aggregate satisfying
  /// schemacpp::ToolArguments; any other type fails to compile with the
  /// offending member and the reason.
  /// @tparam Mode Schema mode for the answer's schema.
  /// @param conversation Conversation that receives the exchange on successful
  /// completion.
  /// @param user_message User text appended transactionally if the turn succeeds.
  /// @param callbacks Optional per-turn observers delivered inside update().
  /// @param options What answer decoding accepts beyond strict rules; strict by
  /// default. Does not change the generated schema.
  /// @return A controllable Turn handle, or an immediate admission error.
  template <typename Answer,
            schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard>
  [[nodiscard]] Result<Turn> send(Conversation& conversation, std::string user_message,
                                  AnswerCallbacks<Answer> callbacks = {},
                                  schemacpp::DecodeOptions options = {});

  /// Requests cooperative cancellation of one accepted turn by identifier.
  ///
  /// This is Turn::cancel() addressed by id, for hosts that retain TurnId values
  /// rather than Turn handles. The contract is identical: a non-empty
  /// TurnCallbacks::on_finished remains attached. When cancellation takes effect,
  /// the outcome is an Error whose category is ErrorCategory::cancelled. An outcome
  /// already produced by the worker is not reversed.
  /// @param turn_id Identifier returned by Turn::id().
  /// @return true only when this call issued the cancellation request; false when
  /// cancellation was already requested, the turn was terminal, no such turn is known
  /// to this Harness, or this Harness is moved from.
  /// @see disconnect(TurnId)
  bool cancel(TurnId turn_id) noexcept;

  /// Clears every callback supplied to send() for one accepted turn by identifier.
  ///
  /// This is Turn::disconnect() addressed by id, for hosts that retain TurnId values
  /// rather than Turn handles. The contract is identical: the turn keeps running,
  /// history still commits or rolls back, the Conversation's busy state still clears,
  /// and nothing further reaches the host.
  /// @param turn_id Identifier returned by Turn::id().
  /// @return true only when this call cleared the callbacks of a turn that had not yet
  /// delivered its terminal outcome; false on a second call, on a finished turn, when
  /// no such turn is known to this Harness, or when this Harness is moved from.
  /// @see cancel(TurnId)
  bool disconnect(TurnId turn_id) noexcept;

  /// Runs one turn synchronously on top of send() and update().
  ///
  /// This waits for the requested turn's network work. It is intended for command line
  /// programs and tests rather than host-owned main loops:
  /// - It pumps update() until this turn terminates, so callbacks and app-thread tool
  ///   handlers belonging to every other accepted turn run inside the call.
  /// - It wakes when a deferred tool reply resolves from another thread. Do not use it
  ///   when a deferred tool can only be resolved by the waiting thread itself (such as
  ///   a UI prompt on the main loop), or the call will block forever; use send() and
  ///   update() instead.
  /// - No Turn handle is exposed for controlling the waited turn.
  /// - Calling it from inside a callback is rejected with ErrorCategory::invalid_state.
  /// - An exception thrown by another turn's callback propagates out of this call and
  ///   disconnects the waited turn; that turn keeps running and still commits its
  ///   history.
  /// - If a callback or tool handler disconnects the waited turn, the call returns
  ///   ErrorCategory::invalid_state with the turn's id, because its outcome can no
  ///   longer reach the caller. That turn keeps running, too.
  /// @param conversation Conversation that receives the exchange on success.
  /// @param user_message User text sent to the configured model.
  /// @return The successful completion or terminal error.
  [[nodiscard]] Result<Completion> send_and_wait(Conversation& conversation,
                                                 std::string user_message);

  /// Runs one structured-answer turn synchronously: send_structured() waited on as
  /// send_and_wait() waits on send(), under the same rules.
  /// @param conversation Conversation that receives the exchange on success.
  /// @param user_message User text sent to the configured model.
  /// @param format Answer schema and validator for this turn.
  /// @return The successful completion, whose `structured` member holds the
  /// accepted answer, or the terminal error.
  [[nodiscard]] Result<Completion> send_and_wait_structured(Conversation& conversation,
                                                            std::string user_message,
                                                            ResponseFormat format);

  /// Asks one question synchronously and decodes the model's typed answer.
  ///
  /// Runs send_and_wait_structured() with harnesscpp::response_format<Answer,
  /// Mode>(options), so it shares that call's rules: it pumps update() for every
  /// accepted turn and is rejected from inside a callback. The completion is returned
  /// beside the value because it carries what the answer alone does not: usage,
  /// attempts, and tool-round counts.
  /// @tparam Answer Reflected answer aggregate satisfying
  /// schemacpp::ToolArguments; any other type fails to compile with the
  /// offending member and the reason.
  /// @tparam Mode Schema mode for the answer's schema.
  /// @param conversation Conversation that receives the exchange on success.
  /// @param user_message User text sent to the configured model.
  /// @param options What answer decoding accepts beyond strict rules; strict by
  /// default. Does not change the generated schema.
  /// @return The decoded answer and its completion, or the terminal error.
  template <typename Answer,
            schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard>
  [[nodiscard]] Result<Answered<Answer>> ask(Conversation& conversation,
                                             std::string user_message,
                                             schemacpp::DecodeOptions options = {});

  /// Pumps queued events, app-thread tool handlers, and callbacks on the calling
  /// thread.
  ///
  /// Reentrant calls are rejected and report UpdateStats::budget_exhausted. Exceptions
  /// escaping an application callback propagate synchronously after the event counts as
  /// delivered; the Harness remains valid.
  /// @param options Soft time and callback limits for this invocation.
  /// @return Delivery and queue statistics.
  UpdateStats update(UpdateOptions options = {});

private:
  class Impl;

  explicit Harness(std::unique_ptr<Impl> impl) noexcept;

  [[nodiscard]] Result<Turn> send_turn(Conversation& conversation,
                                       std::string user_message,
                                       TurnCallbacks callbacks,
                                       std::optional<ResponseFormat> format);
  [[nodiscard]] Result<Completion> wait_for_turn(Conversation& conversation,
                                                 std::string user_message,
                                                 std::optional<ResponseFormat> format);

  std::unique_ptr<Impl> impl_;
};

template <typename Answer, schemacpp::SchemaMode Mode>
Result<Turn> Harness::send(Conversation& conversation, std::string user_message,
                           AnswerCallbacks<Answer> callbacks,
                           schemacpp::DecodeOptions options) {
  constexpr std::string_view problem = schemacpp::tool_arguments_diagnostic<Answer>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return std::unexpected(Error{});
  } else {
    // The validator and on_finished both run on the host thread, inside update(),
    // so the slot they share needs no lock.
    auto accepted = std::make_shared<std::optional<detail::AcceptedAnswer<Answer>>>();
    TurnCallbacks plain{
        .on_tool_request = std::move(callbacks.on_tool_request),
        .on_tool_call = std::move(callbacks.on_tool_call),
    };
    if (callbacks.on_finished) {
      plain.on_finished = [accepted, options,
                           finished = std::move(callbacks.on_finished)](
                              Result<Completion> completion) mutable {
        finished(detail::answered<Answer>(std::move(completion), *accepted, options));
      };
    }
    return send_structured(
        conversation, std::move(user_message),
        detail::keeping_response_format<Answer, Mode>(accepted, options),
        std::move(plain));
  }
}

template <typename Answer, schemacpp::SchemaMode Mode>
Result<Answered<Answer>> Harness::ask(Conversation& conversation,
                                      std::string user_message,
                                      schemacpp::DecodeOptions options) {
  constexpr std::string_view problem = schemacpp::tool_arguments_diagnostic<Answer>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return std::unexpected(Error{});
  } else {
    auto accepted = std::make_shared<std::optional<detail::AcceptedAnswer<Answer>>>();
    return detail::answered<Answer>(
        send_and_wait_structured(
            conversation, std::move(user_message),
            detail::keeping_response_format<Answer, Mode>(accepted, options)),
        *accepted, options);
  }
}

} // namespace harnesscpp
