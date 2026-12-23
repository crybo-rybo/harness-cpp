#pragma once

#if !defined(__cpp_impl_reflection)
#error "harnesscpp requires a compiler implementing P2996 (GCC 16.2 or newer)"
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
#include <type_traits>
#include <utility>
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
// ToolCallContext.
template <typename Type>
concept adoptable_pre_bound_tools =
    std::same_as<Type, schemacpp::BoundTool<>> ||
    std::same_as<Type, std::vector<schemacpp::BoundTool<>>> ||
    std::same_as<Type, schemacpp::ToolSet<>> ||
    std::same_as<Type, schemacpp::BoundTool<ToolCallContext>> ||
    std::same_as<Type, std::vector<schemacpp::BoundTool<ToolCallContext>>> ||
    std::same_as<Type, schemacpp::ToolSet<ToolCallContext>>;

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
} // namespace detail

/// Additive registry of model-callable tools.
///
/// Tools are declared in C++ and registered by reflection: schemacpp generates
/// the argument schema, the argument decoder (strict by default), and the result
/// encoder from the declaration, and the registry holds the result. add() takes a typed
/// argument aggregate and a callable, a function annotated with schemacpp::tool, every
/// such function of a namespace, a toolbox object whose annotated member functions
/// become tools bound to it, or pre-bound schemacpp::BoundTool values, batches, and
/// schemacpp::ToolSet objects.
/// A tool registered with schemacpp::SchemaMode::strict also asks the provider to hold
/// the model to its schema; see ToolDefinition::strict.
/// add_dynamic() is the escape hatch for tools known only at
/// runtime, such as bridged or scripted ones: a hand-written JSON schema and a handler
/// that takes and returns JSON.
///
/// A registry is a standalone value: build one and export its manifest without a
/// Harness, provider configuration, or network stack. Harness::create() takes
/// ownership of a registry and exposes it through Harness::tools(), where
/// registration continues to work after creation. A moved-from registry is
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

  /// Registers one pre-bound schemacpp tool that takes no call context.
  ///
  /// Accepts a BoundTool<> made by schemacpp::make_tool(), moved out of
  /// schemacpp::bind() or schemacpp::ToolSet<>::release(), or built around
  /// schemacpp::bind_handler() or a hand-written schemacpp::ToolFunction<>
  /// (including one that takes const schemacpp::JsonView&). Its input_schema
  /// must be a valid JSON object and its handler must be non-empty; any
  /// BoundTool::output_schema is ignored, and any schemacpp::Error the handler
  /// returns reaches dispatch as ErrorCategory::tool. A BoundTool does not record the
  /// schema mode it was bound with, so a tool bound elsewhere in
  /// schemacpp::SchemaMode::strict is sent without `"strict":true`; bind it through
  /// this registry to send it. The tool is consumed whether or not registration
  /// succeeds.
  /// @param tool Bound tool to adopt, passed as an rvalue.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add(schemacpp::BoundTool<>&& tool);

  /// Registers a batch of pre-bound schemacpp tools that take no call context.
  ///
  /// Accepts the output of schemacpp::bind<Entity>(),
  /// schemacpp::bind(shared_ptr), or schemacpp::ToolSet<>::release() directly,
  /// so modules that bind tools against schemacpp alone can register them here
  /// atomically. Any BoundTool::output_schema is ignored. An empty batch
  /// registers nothing and succeeds; since schemacpp::bind() binds no tools
  /// for a null std::shared_ptr, registering its output does not reject a null
  /// toolbox the way add(std::shared_ptr<Toolbox>) does, so pass the pointer to
  /// that overload instead when a null toolbox should be an error.
  /// @param tools Bound tools to adopt, in registration order, passed as an
  /// rvalue. They are consumed whether or not registration succeeds.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry. Registered all or nothing.
  [[nodiscard]] Status add(std::vector<schemacpp::BoundTool<>>&& tools);

  /// Registers every tool of a schemacpp::ToolSet that takes no call context.
  ///
  /// This is add(set.release()): the tools are registered in the order the set
  /// lists them, all or nothing, and the set is left empty whether or not
  /// registration succeeds.
  /// @param set Tool set to empty into the registry, passed as an rvalue, such
  /// as `std::move(*made)` for the Result that schemacpp::ToolSet<>::make()
  /// returns.
  /// @return As add(std::vector<schemacpp::BoundTool<>>&&).
  [[nodiscard]] Status add(schemacpp::ToolSet<>&& set);

  /// Registers one pre-bound schemacpp tool that receives ToolCallContext.
  ///
  /// Identical to add(schemacpp::BoundTool<>&&), forwarding each call's
  /// ToolCallContext to tool.invoke.
  /// @param tool Bound tool to adopt, passed as an rvalue.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry.
  [[nodiscard]] Status add(schemacpp::BoundTool<ToolCallContext>&& tool);

  /// Registers a batch of pre-bound schemacpp tools that receive ToolCallContext.
  ///
  /// Accepts the output of schemacpp::bind<Entity, ToolCallContext>(),
  /// schemacpp::bind<ToolCallContext>(shared_ptr), or
  /// schemacpp::ToolSet<ToolCallContext>::release() directly. As for
  /// add(std::vector<schemacpp::BoundTool<>>&&), an empty batch, which is what
  /// schemacpp::bind() returns for a null std::shared_ptr, registers nothing
  /// and succeeds.
  /// @param tools Bound tools to adopt, in registration order, passed as an
  /// rvalue. They are consumed whether or not registration succeeds.
  /// @return Success, an immediate validation/duplicate-name error, or
  /// ErrorCategory::invalid_state for an inactive registry. Registered all or nothing.
  [[nodiscard]] Status add(std::vector<schemacpp::BoundTool<ToolCallContext>>&& tools);

  /// Registers every tool of a schemacpp::ToolSet that receives ToolCallContext.
  ///
  /// Identical to add(schemacpp::ToolSet<>&&).
  /// @param set Tool set to empty into the registry, passed as an rvalue.
  /// @return As add(std::vector<schemacpp::BoundTool<ToolCallContext>>&&).
  [[nodiscard]] Status add(schemacpp::ToolSet<ToolCallContext>&& set);

  /// Deleted: pre-bound tools hold move-only handlers and add() takes ownership
  /// of them, so a BoundTool, a batch, or a ToolSet passed as an lvalue (or a
  /// const rvalue) must be std::move'd in.
  template <typename Bound>
    requires detail::adoptable_pre_bound_tools<std::remove_const_t<Bound>>
  Status add(Bound& tools) =
      delete ("ToolRegistry::add takes ownership of pre-bound schemacpp tools (a "
              "BoundTool, a std::vector of them, or a ToolSet), whose handlers are "
              "move-only, so std::move them in");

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

  // Registers tools that this class bound itself, whose schema mode it knows.
  [[nodiscard]] Status add_generated(schemacpp::BoundTool<ToolCallContext> tool,
                                     bool strict);
  [[nodiscard]] Status
  add_generated(std::vector<schemacpp::BoundTool<ToolCallContext>> tools, bool strict);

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
    return add_generated(schemacpp::make_tool<Args, Mode, ToolCallContext>(
                             metadata.name, metadata.description,
                             std::forward<Handler>(handler), options),
                         Mode == schemacpp::SchemaMode::strict);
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
    return add_generated(schemacpp::bind<Entity, Mode, ToolCallContext, Tools>(options),
                         Mode == schemacpp::SchemaMode::strict);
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
    return add_generated(schemacpp::bind<Mode, ToolCallContext, Toolbox, Tools>(
                             std::move(toolbox), options),
                         Mode == schemacpp::SchemaMode::strict);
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

} // namespace harnesscpp
