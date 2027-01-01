#pragma once

#if !defined(__cpp_impl_reflection)
#error "harness-cpp requires a compiler implementing P2996 (GCC 16.2 or newer)"
#endif

#include <concepts>
#include <cstddef>
#include <harnesscpp/error.hpp>
#include <harnesscpp/tool.hpp>
#include <memory>
#include <meta>
#include <schemacpp/codec.hpp>
#include <schemacpp/decode_options.hpp>
#include <schemacpp/diagnostics.hpp>
#include <schemacpp/json.hpp>
#include <schemacpp/tools.hpp>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace harnesscpp {

namespace detail {
class ToolRegistryAccess;

template <typename Type> inline constexpr bool is_shared_ptr_v = false;
template <typename Type>
inline constexpr bool is_shared_ptr_v<std::shared_ptr<Type>> = true;

template <typename Type> inline constexpr bool is_bound_tool_v = false;
template <typename Context>
inline constexpr bool is_bound_tool_v<schemacpp::BoundTool<Context>> = true;

template <typename Type> inline constexpr bool is_bound_tool_vector_v = false;
template <typename Context>
inline constexpr bool
    is_bound_tool_vector_v<std::vector<schemacpp::BoundTool<Context>>> = true;

template <typename Type> inline constexpr bool is_tool_set_v = false;
template <typename Context>
inline constexpr bool is_tool_set_v<schemacpp::ToolSet<Context>> = true;

// A pre-bound schemacpp tool, a batch of them, or a ToolSet, for any context.
template <typename Type>
concept pre_bound_tools =
    is_bound_tool_v<Type> || is_bound_tool_vector_v<Type> || is_tool_set_v<Type>;

// The pre-bound forms add() adopts: those whose context is none or
// ToolCallContext. A deduced lvalue or const source is not one of them.
template <typename Type>
concept adoptable_pre_bound_tools =
    std::same_as<Type, schemacpp::BoundTool<>> ||
    std::same_as<Type, std::vector<schemacpp::BoundTool<>>> ||
    std::same_as<Type, schemacpp::ToolSet<>> ||
    std::same_as<Type, schemacpp::BoundTool<ToolCallContext>> ||
    std::same_as<Type, std::vector<schemacpp::BoundTool<ToolCallContext>>> ||
    std::same_as<Type, schemacpp::ToolSet<ToolCallContext>>;

// The arguments of an add(sources...) call that can adopt all of them.
template <typename... Sources>
concept tool_sources =
    sizeof...(Sources) > 0 && (adoptable_pre_bound_tools<Sources> && ...);

// One tool of such a call, bound for either context.
using PreBoundTool =
    std::variant<schemacpp::BoundTool<>, schemacpp::BoundTool<ToolCallContext>>;

// Moves every tool of one source to the end of `batch`.
template <adoptable_pre_bound_tools Source>
void take_tools(Source&& source, std::vector<PreBoundTool>& batch) {
  if constexpr (is_tool_set_v<Source>) {
    take_tools(source.release(), batch);
  } else if constexpr (is_bound_tool_v<Source>) {
    batch.emplace_back(std::move(source));
  } else {
    auto moved = std::exchange(source, {});
    batch.reserve(batch.size() + moved.size());
    for (auto& tool : moved) {
      batch.emplace_back(std::move(tool));
    }
  }
}

// add(Toolbox&&) takes any class object other than a shared_ptr or pre-bound
// schemacpp tools, which have overloads of their own; whether it is a valid
// toolbox is reported by a diagnostic.
template <typename Type>
concept owned_toolbox_candidate = std::is_class_v<std::remove_cvref_t<Type>> &&
                                  !is_shared_ptr_v<std::remove_cvref_t<Type>> &&
                                  !pre_bound_tools<std::remove_cvref_t<Type>>;

// `text` after the name of `Type`, as a string that outlives constant evaluation.
template <typename Type>
consteval std::string_view type_diagnostic(const std::string_view text) {
  std::string message{std::meta::display_string_of(std::meta::dealias(^^Type))};
  message.append(text);
  return {std::define_static_string(message), message.size()};
}

// add(Toolbox&&) takes ownership, so it needs an rvalue it can move from.
template <typename Passed> consteval std::string_view owned_toolbox_diagnostic() {
  using Owned = std::remove_cvref_t<Passed>;
  if constexpr (std::is_lvalue_reference_v<Passed>) {
    return type_diagnostic<Owned>(
        " is passed as an lvalue: ToolRegistry::add(Toolbox&&) takes ownership of a "
        "toolbox, so std::move it in, or share it through std::shared_ptr");
  } else if constexpr (!std::constructible_from<Owned, Passed>) {
    return type_diagnostic<Owned>(
        " cannot be moved into the registry; share it through std::shared_ptr "
        "instead");
  } else {
    return schemacpp::toolbox_diagnostic<Owned, ToolCallContext>();
  }
}

template <typename Type> inline constexpr bool is_tool_reply_v = false;
template <typename Value>
inline constexpr bool is_tool_reply_v<ToolReply<Value>> = true;

template <typename Type> struct tool_reply_value {
  using type = void;
};
template <typename Value> struct tool_reply_value<ToolReply<Value>> {
  using type = Value;
};

template <typename Signature> struct deferred_signature_traits {
  static constexpr bool valid = false;
};

template <typename Return, typename... Params>
struct deferred_signature_traits<Return (*)(Params...)> {
  static constexpr bool valid = true;
  using return_type = Return;
  using params = std::tuple<Params...>;
};

template <typename Return, typename... Params>
struct deferred_signature_traits<Return (*)(Params...) noexcept>
    : deferred_signature_traits<Return (*)(Params...)> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) const> {
  static constexpr bool valid = true;
  using return_type = Return;
  using params = std::tuple<Params...>;
};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) const noexcept>
    : deferred_signature_traits<Return (Owner::*)(Params...) const> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) const&>
    : deferred_signature_traits<Return (Owner::*)(Params...) const> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) const & noexcept>
    : deferred_signature_traits<Return (Owner::*)(Params...) const> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...)> {
  static constexpr bool valid = true;
  using return_type = Return;
  using params = std::tuple<Params...>;
};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) noexcept>
    : deferred_signature_traits<Return (Owner::*)(Params...)> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) &>
    : deferred_signature_traits<Return (Owner::*)(Params...)> {};

template <typename Owner, typename Return, typename... Params>
struct deferred_signature_traits<Return (Owner::*)(Params...) & noexcept>
    : deferred_signature_traits<Return (Owner::*)(Params...)> {};

template <typename Callable>
concept has_unique_call_operator = requires { &Callable::operator(); };

template <typename Callable> struct deferred_callable_traits {
  static constexpr bool valid = false;
};

template <typename Callable>
  requires(std::is_pointer_v<Callable> &&
           std::is_function_v<std::remove_pointer_t<Callable>>)
struct deferred_callable_traits<Callable> : deferred_signature_traits<Callable> {};

template <typename Callable>
  requires(std::is_class_v<Callable> && has_unique_call_operator<Callable>)
struct deferred_callable_traits<Callable>
    : deferred_signature_traits<decltype(&Callable::operator())> {};

template <typename Type> consteval std::string display_type() {
  return std::string{std::meta::display_string_of(std::meta::dealias(^^Type))};
}

consteval std::string_view freeze_diagnostic(const std::string& message) {
  return message.empty()
             ? std::string_view{}
             : std::string_view{std::define_static_string(message), message.size()};
}

template <typename Handler, typename Args,
          schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard>
consteval std::string_view deferred_handler_diagnostic() {
  if constexpr (constexpr auto args_problem =
                    schemacpp::tool_arguments_diagnostic<Args>();
                !args_problem.empty()) {
    return args_problem;
  } else if constexpr (Mode == schemacpp::SchemaMode::strict &&
                       !schemacpp::strict_schema_diagnostic<Args>().empty()) {
    return schemacpp::strict_schema_diagnostic<Args>();
  } else {
    using Callable = std::decay_t<Handler>;
    const auto handler_name = display_type<Callable>();
    const auto args_name = display_type<Args>();
    if constexpr (!std::constructible_from<Callable, Handler> ||
                  !std::move_constructible<Callable>) {
      return freeze_diagnostic(
          handler_name + " cannot be stored: a handler must be move-constructible");
    } else if constexpr (!deferred_callable_traits<Callable>::valid) {
      return freeze_diagnostic(
          handler_name + " is not a valid deferred tool handler for " + args_name +
          ": expected a non-overloaded, non-generic callable taking (" + args_name +
          ", harnesscpp::ToolReply<T>) or (const harnesscpp::ToolCallContext&, " +
          args_name + ", harnesscpp::ToolReply<T>)");
    } else {
      using Traits = deferred_callable_traits<Callable>;
      using Params = typename Traits::params;
      if constexpr (std::tuple_size_v<Params> == 0) {
        return freeze_diagnostic(
            handler_name + " is not a valid deferred tool handler for " + args_name +
            ": expected (" + args_name +
            ", harnesscpp::ToolReply<T>) or (const harnesscpp::ToolCallContext&, " +
            args_name + ", harnesscpp::ToolReply<T>)");
      } else {
        using Last = std::tuple_element_t<std::tuple_size_v<Params> - 1, Params>;
        using Reply = std::remove_cvref_t<Last>;
        if constexpr (!is_tool_reply_v<Reply>) {
          return freeze_diagnostic(
              handler_name + " is not a valid deferred tool handler for " + args_name +
              ": last parameter must be harnesscpp::ToolReply<T>, expected (" +
              args_name +
              ", harnesscpp::ToolReply<T>) or (const harnesscpp::ToolCallContext&, " +
              args_name + ", harnesscpp::ToolReply<T>)");
        } else if constexpr (std::is_lvalue_reference_v<Last> ||
                             std::is_const_v<std::remove_reference_t<Last>>) {
          return freeze_diagnostic(
              handler_name + " takes " + display_type<Last>() +
              "; harnesscpp::ToolReply<T> is move-only and must be taken by non-const "
              "value or rvalue reference");
        } else {
          constexpr bool takes_context =
              std::invocable<const Callable&, const ToolCallContext&, Args, Reply>;
          constexpr bool takes_plain = std::invocable<const Callable&, Args, Reply>;
          constexpr bool invocable_non_const =
              std::invocable<Callable&, const ToolCallContext&, Args, Reply> ||
              std::invocable<Callable&, Args, Reply>;
          if constexpr (takes_context || takes_plain) {
            if constexpr (!std::is_void_v<typename Traits::return_type>) {
              return freeze_diagnostic(
                  handler_name + " returns " +
                  display_type<typename Traits::return_type>() +
                  "; a deferred tool handler must return void and resolve through " +
                  display_type<Reply>());
            } else {
              return {};
            }
          } else if constexpr (invocable_non_const) {
            return freeze_diagnostic(
                handler_name +
                " is invocable only when it is not const; a handler is called as "
                "const, so its call operator must be const, and state it changes must "
                "live outside it, such as behind a pointer it captures");
          } else {
            return freeze_diagnostic(handler_name + " is not invocable as (" +
                                     args_name + ", " + display_type<Reply>() +
                                     ") or as (const harnesscpp::ToolCallContext&, " +
                                     args_name + ", " + display_type<Reply>() +
                                     "); a context parameter must come first");
          }
        }
      }
    }
  }
}

template <typename Handler> struct deferred_reply_type {
  using params = typename deferred_callable_traits<std::decay_t<Handler>>::params;
  using reply =
      std::remove_cvref_t<std::tuple_element_t<std::tuple_size_v<params> - 1, params>>;
  using value = typename tool_reply_value<reply>::type;
};

// Context passed to schemacpp::bind_handler so deferred tools reuse schemacpp's
// exact argument decoding and ErrorStage::arguments / ErrorStage::invalid_default
// classification without duplicating internal staging logic.
struct DeferredDecodeSink {
  void* destination{};
};
} // namespace detail

/// Additive registry of model-callable tools.
///
/// Tools are declared in C++ and registered by reflection: schemacpp generates
/// the argument schema, the argument decoder (strict by default), and the result
/// encoder from the declaration, and the registry holds the result. add() takes a typed
/// argument aggregate and a callable, a function annotated with schemacpp::tool, every
/// such function of a namespace, a toolbox object whose annotated member functions
/// become tools bound to it, or any mix of pre-bound schemacpp::BoundTool values,
/// vectors of them, and schemacpp::ToolSet objects.
/// A tool registered with schemacpp::SchemaMode::strict also asks the provider to hold
/// the model to its schema; see ToolDefinition::strict.
/// add_deferred() registers a reflected tool that resolves later through a move-only
/// ToolReply<T> without blocking Harness::update(). add_dynamic() and
/// add_deferred_dynamic() are the escape hatches for tools known only at runtime, such
/// as bridged or scripted ones: a hand-written JSON schema and a handler that takes
/// and returns (or resolves with) JSON.
///
/// A registry is a standalone value: build one and export its manifest without a
/// Harness, provider configuration, or network stack. Harness::create() takes
/// ownership of a registry and exposes it through Harness::tools(), where
/// registration continues to work after creation. ConversationConfig::tools takes one
/// for a single Conversation instead. A moved-from registry is
/// inactive and every operation on it reports emptiness or
/// ErrorCategory::invalid_state.
///
/// Every registration call is atomic: a call that registers several tools checks
/// all of them, including their names against each other and against the
/// registry, before it inserts any, so a failed call changes nothing.
/// Registrations are snapshotted when a turn is accepted. Adding a tool therefore
/// affects only later turns. Duplicate names are rejected and registrations cannot
/// be replaced or removed. Use one registry from one host thread; every handler
/// runs on that thread, inside Harness::update().
class ToolRegistry final {
public:
  /// Creates an empty, active registry that any host thread can populate.
  ToolRegistry();

  /// Destroys the registry and its registrations.
  ~ToolRegistry();

  /// Moves ownership of the registrations, leaving the source inactive.
  ToolRegistry(ToolRegistry&&) noexcept;

  /// Replaces this registry with another moved registry.
  /// @return This registry.
  ToolRegistry& operator=(ToolRegistry&&) noexcept;

  /// Registries are not copyable.
  ToolRegistry(const ToolRegistry&) = delete;

  /// Registries are not copy-assignable.
  ToolRegistry& operator=(const ToolRegistry&) = delete;

  /// Registers a callable whose arguments are a reflected aggregate.
  ///
  /// The argument schema is generated as schemacpp::input_schema_v<Args, Mode>,
  /// incoming JSON is decoded into `Args` under `options` (strict by default;
  /// `options` never changes the generated schema), and the typed return is
  /// encoded back to JSON. A handler may take a leading const ToolCallContext& to
  /// learn which turn, round, and call it is running for; the context is borrowed
  /// for the invocation only. It may return a supported value, a Result of one,
  /// `void`, or schemacpp::Status; the last two send `{}` on success. A failure
  /// reaches the model and the host as an ErrorCategory::tool error.
  ///
  /// The handler is called as const, so a mutable lambda, or a functor whose call
  /// operator is not const, fails to compile. State that calls change lives outside
  /// it: behind a reference or pointer it captures, or in a toolbox. An
  /// add_dynamic() handler has no such rule.
  ///
  /// The template is unconstrained so that a rejected type fails with a diagnostic
  /// naming the offending member and the reason; schemacpp::ToolArguments
  /// and schemacpp::ToolHandlerFor are the SFINAE-friendly form of the same
  /// checks. This is schemacpp::make_tool<Args, Mode, ToolCallContext>(), registered;
  /// the output schema it infers is ignored, as for any pre-bound tool.
  /// @tparam Args Complete reflected argument aggregate satisfying
  /// schemacpp::ToolArguments.
  /// @tparam Mode Schema mode for the tool. Use strict for a provider that enforces
  /// `"strict":true`, and compact to share repeated object schemas in local $defs.
  /// @tparam Handler Move-constructible callable, invocable when const, satisfying
  /// schemacpp::ToolHandlerFor<Handler, Args, ToolCallContext>.
  /// @param metadata Provider-visible tool name and description.
  /// @param handler Callable invoked with Args moved by value, optionally preceded
  /// by a const ToolCallContext& naming the call being serviced.
  /// @param options What argument decoding accepts beyond strict rules; strict by
  /// default. Does not change the generated schema.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  template <typename Args, schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Handler>
  [[nodiscard]] Status add(ToolMetadata metadata, Handler&& handler,
                           schemacpp::DecodeOptions options = {});

  /// Registers one annotated function, or every annotated function of a namespace.
  ///
  /// This is schemacpp::bind<Entity, Mode, ToolCallContext>(), registered.
  /// `tools.add<^^forecast>()` registers a function declared with
  /// `[[= schemacpp::tool{"description"}]]`; `tools.add<^^npc_tools>()`
  /// registers every function so declared directly in that namespace, in
  /// declaration order. A tool is named after the function unless a
  /// schemacpp::name annotation overrides it. Its parameters, aside from an
  /// optional leading const ToolCallContext& and any parameter whose type has a
  /// schemacpp::supplier<Parameter, ToolCallContext> specialization (filled
  /// from the call context in any position, omitted from the schema, and able
  /// to refuse a call with schemacpp::fail()), are either nothing (the tool
  /// takes `{}`), one plain aggregate (the argument object, as for add<Args>()),
  /// or any other list of named parameters of supported types, which is
  /// synthesized into an argument object with one member per parameter. Such a
  /// parameter takes the annotations a member takes, such as
  /// schemacpp::description and schemacpp::range, and one with a default
  /// argument is optional: a call that leaves it out uses the default. It
  /// returns what an add<Args>() handler may return. A function that breaks
  /// these rules fails to compile with its name and the reason.
  /// Registration reads the declarations that precede the call in the calling
  /// translation unit: a namespace is open, so the tools registered are the ones
  /// declared in it before the call, and a function's name, description, and
  /// parameter names are the ones its declarations so far give it. Two
  /// translation units that see different declarations each register what they
  /// see.
  /// @tparam Entity Reflection of a tool function, a static member function, or a
  /// namespace.
  /// @tparam Mode Schema mode for each tool.
  /// @tparam Tools Leave defaulted. The tools `Entity` holds at the call site, each
  /// with the name, description, and parameter names seen there; it gives each
  /// distinct view its own specialization, which the linker cannot merge with
  /// another translation unit's. It is schemacpp::tools_of(), computed here so
  /// that it is this call site's view.
  /// @param options What argument decoding accepts beyond strict rules; strict by
  /// default. Does not change generated schemas.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry. A namespace is
  /// registered all or nothing.
  template <std::meta::info Entity,
            schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Tools = typename[:schemacpp::tools_of(Entity, ^^ToolCallContext):]>
  [[nodiscard]] Status add(schemacpp::DecodeOptions options = {});

  /// Registers a shared toolbox: every tool member function of `Toolbox`, bound to
  /// this object.
  ///
  /// The member functions follow the rules of add<^^function>(). Each registration
  /// holds a copy of the pointer, so the toolbox lives while the registry, or any
  /// turn that snapshotted these tools, still holds one, and the last of those is
  /// released on the host thread. Handlers run on that thread inside
  /// Harness::update(), so the toolbox's state needs no locking. A `const`
  /// toolbox admits only const member functions. A member function with an
  /// explicit object parameter is called on the toolbox, which must initialize
  /// that parameter as an lvalue, `const` when the toolbox is; the parameters
  /// after it follow the rules of add<^^function>().
  /// @tparam Mode Schema mode for each tool.
  /// @tparam Toolbox Class satisfying schemacpp::Toolbox<Toolbox,
  /// ToolCallContext>.
  /// @tparam Tools Leave defaulted. The tool member functions of `Toolbox` as the
  /// call site sees them, since an out-of-class definition can annotate a member
  /// in some translation units only; see add<^^Entity>().
  /// @param toolbox Non-null toolbox to share.
  /// @param options What argument decoding accepts beyond strict rules; strict by
  /// default. Does not change generated schemas.
  /// @return Success, ErrorCategory::invalid_argument for a null toolbox or an
  /// immediate validation/duplicate-name error, or ErrorCategory::invalid_state
  /// for an inactive registry. The toolbox is registered all or nothing.
  template <schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Toolbox,
            typename Tools =
                typename[:schemacpp::toolbox_tools_of(^^Toolbox, ^^ToolCallContext):]>
  [[nodiscard]] Status add(std::shared_ptr<Toolbox> toolbox,
                           schemacpp::DecodeOptions options = {});

  /// Registers an owned toolbox: moves it into the registry, then registers it as
  /// add(std::shared_ptr<Toolbox>) would.
  ///
  /// The registry owns the only reference, so the toolbox's state is reachable
  /// only through its tools. Share it through std::shared_ptr instead when the
  /// host needs to see that state too.
  /// @tparam Mode Schema mode for each tool.
  /// @tparam Toolbox Movable class satisfying schemacpp::Toolbox<Toolbox,
  /// ToolCallContext>, passed as an rvalue.
  /// @tparam Tools Leave defaulted, as for add(std::shared_ptr<Toolbox>).
  /// @param toolbox Toolbox to take ownership of.
  /// @param options What argument decoding accepts beyond strict rules; strict by
  /// default. Does not change generated schemas.
  /// @return As add(std::shared_ptr<Toolbox>).
  template <schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Toolbox,
            typename Tools =
                typename[:schemacpp::toolbox_tools_of(^^std::remove_cvref_t<Toolbox>,
                                                      ^^ToolCallContext):]>
    requires detail::owned_toolbox_candidate<Toolbox>
  [[nodiscard]] Status add(Toolbox&& toolbox, schemacpp::DecodeOptions options = {});

  /// Registers tools that schemacpp has already bound, from one or more sources.
  ///
  /// A source is a schemacpp::BoundTool, a std::vector of them, such as
  /// schemacpp::bind() returns, or a schemacpp::ToolSet. Its tools take no context
  /// or a ToolCallContext, and one call can mix every form, so modules that bind
  /// their tools against schemacpp alone register together:
  /// `tools.add(std::move(tool_set), schemacpp::bind<^^weather>())`.
  ///
  /// Tools are registered in argument order, all or nothing: each input_schema must
  /// be a JSON object, each handler non-empty, and each name unique across the
  /// sources and the registry. BoundTool::output_schema is ignored, and an error a
  /// handler returns reaches dispatch as ErrorCategory::tool.
  ///
  /// A BoundTool does not record the schema mode it was bound with, so one bound in
  /// schemacpp::SchemaMode::strict is sent without `"strict":true`. Bind it through
  /// this registry to send it.
  ///
  /// The handlers are move-only, so an lvalue does not compile, and neither does a
  /// source bound for another context. Every source is consumed whether or not
  /// registration succeeds, which leaves a vector or a ToolSet empty.
  ///
  /// An empty source registers nothing and is not an error. schemacpp::bind()
  /// returns one for a null std::shared_ptr; pass the pointer to
  /// add(std::shared_ptr<Toolbox>) when a null toolbox should be an error.
  /// @param sources Pre-bound tools to adopt, passed as rvalues.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  template <typename... Sources>
    requires detail::tool_sources<Sources...>
  [[nodiscard]] Status add(Sources&&... sources);

  /// Deleted: states the rule when some argument is pre-bound but not every
  /// argument can be adopted.
  template <typename... Sources>
    requires((detail::pre_bound_tools<std::remove_cvref_t<Sources>> || ...) &&
             !detail::tool_sources<Sources...>)
  Status add(Sources&&... sources) =
      delete ("ToolRegistry::add takes ownership of pre-bound schemacpp tools: every "
              "argument must be a BoundTool, a std::vector of them or a ToolSet, bound "
              "with no context or with harnesscpp::ToolCallContext, and moved in with "
              "std::move");

  /// Registers a dynamic tool: a hand-written schema and a JSON handler.
  ///
  /// This is the escape hatch for tools that exist only at runtime, such as ones
  /// bridged from a script or another process. Prefer add() for tools declared in
  /// C++. The handler executes synchronously inside Harness::update() on its
  /// calling thread and owns validation of its arguments against the schema.
  /// @param definition Valid provider-visible name, description, and object schema.
  /// @param handler Move-only callable that receives canonical argument JSON.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add_dynamic(ToolDefinition definition, ToolHandler handler);

  /// Registers a dynamic tool whose handler also receives its call identity.
  ///
  /// Behaves exactly like the ToolHandler overload; the handler additionally learns
  /// which turn, round, and call it is servicing. The context is borrowed for the
  /// invocation only.
  /// @param definition Valid provider-visible name, description, and object schema.
  /// @param handler Move-only callable that receives the call context and canonical
  /// argument JSON.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add_dynamic(ToolDefinition definition,
                                   ContextualToolHandler handler);

  /// Registers a reflected deferred tool whose handler resolves through a ToolReply<T>.
  ///
  /// The argument schema is generated as schemacpp::input_schema_v<Args, Mode>,
  /// incoming JSON is decoded into `Args` under `options` (strict by default;
  /// `options` never changes the generated schema), and the handler is invoked on the
  /// host thread inside Harness::update() with `Args` and a move-only `ToolReply<T>`
  /// (optionally preceded by `const ToolCallContext&`). The handler must return `void`
  /// and be callable as `const`, as for add<Args>().
  ///
  /// The handler may resolve `reply` inline before returning (same as an ordinary
  /// tool) or move it elsewhere — including to another thread — to resolve later
  /// without blocking Harness::update() or other conversations. A handler that throws
  /// a std::exception before resolving is reported with ErrorStage::exception and the
  /// fixed model error, matching add(). Dropping an unresolved reply sends a tool
  /// error to the model so the turn never hangs.
  /// @tparam Args Complete reflected argument aggregate satisfying
  /// schemacpp::ToolArguments.
  /// @tparam Mode Schema mode for the tool. Use strict to send `"strict":true`, and
  /// compact to share repeated object schemas in local $defs.
  /// @tparam Handler Move-constructible, const-callable handler taking `(Args,
  /// ToolReply<T>)` or `(const ToolCallContext&, Args, ToolReply<T>)` and returning
  /// `void`.
  /// @param metadata Provider-visible tool name and description.
  /// @param handler Callable invoked with decoded Args and a move-only ToolReply<T>.
  /// @param options What argument decoding accepts beyond strict rules; strict by
  /// default. Does not change the generated schema.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  template <typename Args, schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Handler>
  [[nodiscard]] Status add_deferred(ToolMetadata metadata, Handler&& handler,
                                    schemacpp::DecodeOptions options = {});

  /// Registers a dynamic deferred tool: a hand-written schema and a JSON handler that
  /// resolves through ToolReply<schemacpp::Json>.
  ///
  /// Behaves like add_dynamic() for validation, schema compaction, `strict`,
  /// manifests, admission, call limits, and snapshots, while letting the handler
  /// finish asynchronously without blocking Harness::update().
  /// @param definition Valid provider-visible name, description, and object schema.
  /// @param handler Move-only callable that receives canonical argument JSON and a
  /// ToolReply<schemacpp::Json>.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add_deferred_dynamic(ToolDefinition definition,
                                            DeferredToolHandler handler);

  /// Registers a dynamic deferred tool whose handler also receives its call identity.
  ///
  /// Behaves like the DeferredToolHandler overload; the handler additionally learns
  /// which turn, round, and call it is servicing. The context is borrowed for the
  /// invocation only.
  /// @param definition Valid provider-visible name, description, and object schema.
  /// @param handler Move-only callable that receives the call context, canonical
  /// argument JSON, and a ToolReply<schemacpp::Json>.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add_deferred_dynamic(ToolDefinition definition,
                                            ContextualDeferredToolHandler handler);

  /// Returns the number of registrations currently available to future turns.
  /// @return Registration count, or 0 for an inactive registry.
  [[nodiscard]] std::size_t size() const noexcept;

  /// Reports whether no tools are registered.
  /// @return true when size() is zero.
  [[nodiscard]] bool empty() const noexcept;

  /// Reports whether a tool with the given name is registered.
  /// @param name Tool name to look for. Comparison is exact.
  /// @return true when a registration with that name exists; false for an inactive
  /// registry.
  [[nodiscard]] bool contains(std::string_view name) const noexcept;

  /// Lists every registered tool name in registration order.
  /// @return The names, or an empty vector for an inactive registry.
  [[nodiscard]] std::vector<std::string> names() const;

  /// Exports the currently registered LLM tool contracts as a JSON manifest.
  ///
  /// The version-1 document contains a tools array in registration order. Each
  /// entry contains name, description, and input_schema (a JSON object). Both
  /// reflected and dynamic registrations are included. Export does not invoke
  /// handlers or contact a provider, and needs no Harness: a registry built on
  /// its own exports the same manifest a Harness-owned one would. Later
  /// registrations appear only in subsequent exports, independently of any
  /// in-flight turn's frozen tool set. The manifest's own keys are emitted in lexical
  /// order; each input_schema keeps the order it is sent to the model in, which for a
  /// generated one is declaration order.
  /// @return The manifest on one line, or ErrorCategory::invalid_state if the registry
  /// is inactive or its manifest cannot be encoded.
  [[nodiscard]] Result<schemacpp::Json> to_json() const;

private:
  class Impl;

  // Registers all of `batch` or nothing. `strict` becomes every ToolDefinition::strict.
  [[nodiscard]] Status add_batch(std::vector<detail::PreBoundTool> batch, bool strict);

  // Registers one already-adapted deferred tool entry.
  [[nodiscard]] Status add_deferred_entry(ToolDefinition definition,
                                          detail::DispatchedDeferredHandler handler);

  // Registers tools this class bound itself, whose schema mode it knows.
  template <schemacpp::SchemaMode Mode, typename Source>
  [[nodiscard]] Status add_generated(Source source) {
    std::vector<detail::PreBoundTool> batch;
    detail::take_tools(std::move(source), batch);
    return add_batch(std::move(batch), Mode == schemacpp::SchemaMode::strict);
  }

  std::unique_ptr<Impl> impl_;

  friend class detail::ToolRegistryAccess;
};

template <typename Args, schemacpp::SchemaMode Mode, typename Handler>
Status ToolRegistry::add(ToolMetadata metadata, Handler&& handler,
                         schemacpp::DecodeOptions options) {
  constexpr std::string_view problem =
      schemacpp::tool_handler_diagnostic<Handler, Args, ToolCallContext>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    return add_generated<Mode>(schemacpp::make_tool<Args, Mode, ToolCallContext>(
        metadata.name, metadata.description, std::forward<Handler>(handler), options));
  }
}

template <std::meta::info Entity, schemacpp::SchemaMode Mode, typename Tools>
Status ToolRegistry::add(schemacpp::DecodeOptions options) {
  constexpr std::string_view problem =
      schemacpp::tools_diagnostic<Entity, ToolCallContext>(
          "harnesscpp::ToolRegistry::add");
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    return add_generated<Mode>(
        schemacpp::bind<Entity, Mode, ToolCallContext, Tools>(options));
  }
}

template <schemacpp::SchemaMode Mode, typename Toolbox, typename Tools>
Status ToolRegistry::add(std::shared_ptr<Toolbox> toolbox,
                         schemacpp::DecodeOptions options) {
  constexpr std::string_view problem =
      schemacpp::toolbox_diagnostic<Toolbox, ToolCallContext>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    if (toolbox == nullptr) {
      return std::unexpected(Error{
          .category = ErrorCategory::invalid_argument,
          .message = "toolbox must not be null",
      });
    }
    return add_generated<Mode>(schemacpp::bind<Mode, ToolCallContext, Toolbox, Tools>(
        std::move(toolbox), options));
  }
}

template <schemacpp::SchemaMode Mode, typename Toolbox, typename Tools>
  requires detail::owned_toolbox_candidate<Toolbox>
Status ToolRegistry::add(Toolbox&& toolbox, schemacpp::DecodeOptions options) {
  constexpr std::string_view problem = detail::owned_toolbox_diagnostic<Toolbox>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    // Forwards this call site's view explicitly: a default computed inside this
    // body would be keyed on the class alone.
    using Owned = std::remove_cvref_t<Toolbox>;
    return add<Mode, Owned, Tools>(
        std::make_shared<Owned>(std::forward<Toolbox>(toolbox)), options);
  }
}

template <typename... Sources>
  requires detail::tool_sources<Sources...>
Status ToolRegistry::add(Sources&&... sources) {
  std::vector<detail::PreBoundTool> batch;
  (detail::take_tools(std::move(sources), batch), ...);
  return add_batch(std::move(batch), false);
}

template <typename Args, schemacpp::SchemaMode Mode, typename Handler>
Status ToolRegistry::add_deferred(ToolMetadata metadata, Handler&& handler,
                                  schemacpp::DecodeOptions options) {
  constexpr std::string_view problem =
      detail::deferred_handler_diagnostic<Handler, Args, Mode>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    using Callable = std::decay_t<Handler>;
    using Reply = typename detail::deferred_reply_type<Handler>::reply;
    constexpr bool takes_context =
        std::invocable<const Callable&, const ToolCallContext&, Args, Reply>;
    ToolDefinition definition{
        .name = std::move(metadata.name),
        .description = std::move(metadata.description),
        .input_schema =
            schemacpp::Json{.text = std::string{schemacpp::input_schema_v<Args, Mode>}},
        .strict = Mode == schemacpp::SchemaMode::strict,
    };
    auto decode_args = schemacpp::bind_handler<Args, detail::DeferredDecodeSink>(
        [](const detail::DeferredDecodeSink& sink, Args arguments) {
          static_cast<std::optional<Args>*>(sink.destination)
              ->emplace(std::move(arguments));
        },
        options);
    detail::DispatchedDeferredHandler adapted{
        [callable = Callable{std::forward<Handler>(handler)},
         decode_args = std::move(decode_args)](
            const ToolCallContext& context, const schemacpp::Json& input,
            detail::DeferredReplySource& source) -> std::optional<Error> {
          std::optional<Args> arguments{};
          if (auto decoded = decode_args(detail::DeferredDecodeSink{&arguments},
                                         std::string_view{input.text});
              !decoded) {
            return tool_error(std::move(decoded.error()));
          }
          Reply reply{source.make_handle()};
          if constexpr (takes_context) {
            std::invoke(callable, context, std::move(*arguments), std::move(reply));
          } else {
            std::invoke(callable, std::move(*arguments), std::move(reply));
          }
          return std::nullopt;
        }};
    return add_deferred_entry(std::move(definition), std::move(adapted));
  }
}

} // namespace harnesscpp
