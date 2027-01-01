#include <cstddef>
#include <cstdint>
#include <harnesscpp/tool_registry.hpp>
#include <map>
#include <schemacpp/diagnostics.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

consteval bool has_text(const std::string_view haystack,
                        const std::string_view needle) {
  if (needle.size() > haystack.size()) {
    return false;
  }
  for (std::size_t offset = 0; offset + needle.size() <= haystack.size(); ++offset) {
    bool match = true;
    for (std::size_t index = 0; index < needle.size(); ++index) {
      if (haystack[offset + index] != needle[index]) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

struct UnsupportedArguments {
  char value{};
};

struct Arguments {
  int value{};
};

struct UnsupportedArgHandler {
  int operator()(UnsupportedArguments) const { return 0; }
};

struct WrongOrderHandler {
  int operator()(Arguments, const harnesscpp::ToolCallContext&) const { return 0; }
};

struct MutableHandler {
  int calls{};
  int operator()(Arguments) { return ++calls; }
};

class EmptyLamp {
public:
  void toggle() { lit_ = !lit_; }

private:
  bool lit_{};
};

namespace lamp_tools {
[[= schemacpp::tool{"Switch the lamp on"}]] inline bool switch_on() { return true; }
[[= schemacpp::tool{"Brightness"}]] inline int brightness = 3;
[[= schemacpp::tool{"Dim the lamp"}]] inline bool dim(std::int32_t level,
                                                      std::int32_t) {
  return level > 0;
}
[[= schemacpp::tool{"Rename the lamp"}]] inline bool rename(std::string& name) {
  return !name.empty();
}
} // namespace lamp_tools

struct BadResultLamp {
  [[= schemacpp::tool{"Describe the lamp"}]] const char* describe() const {
    return "lit";
  }
};

struct DupLamp {
  [[= schemacpp::tool{"Switch the lamp on"}]] bool toggle() { return true; }
  [[ = schemacpp::tool{"Switch the lamp off"},
     = schemacpp::name{"toggle"} ]] bool switch_off() {
    return false;
  }
};

struct Lamp {
  bool lit{};
  [[= schemacpp::tool{"Toggle the lamp"}]] bool toggle() { return lit = !lit; }
};

static_assert(has_text(
    schemacpp::tool_handler_diagnostic<UnsupportedArgHandler, UnsupportedArguments,
                                       harnesscpp::ToolCallContext>(),
    "does not satisfy schemacpp::ToolArguments: "
    "UnsupportedArguments::value: char is a character type"));

static_assert(has_text(schemacpp::tool_handler_diagnostic<
                           WrongOrderHandler, Arguments, harnesscpp::ToolCallContext>(),
                       "is not invocable as (Arguments) or as (const "
                       "harnesscpp::ToolCallContext&, Arguments)"));

static_assert(
    has_text(schemacpp::tool_handler_diagnostic<MutableHandler, Arguments,
                                                harnesscpp::ToolCallContext>(),
             "a handler is called as const, so its call operator must be const"));

static_assert(
    has_text(schemacpp::toolbox_diagnostic<EmptyLamp, harnesscpp::ToolCallContext>(),
             "EmptyLamp does not satisfy schemacpp::Toolbox: EmptyLamp declares no "
             "function annotated with schemacpp::tool"));

static_assert(has_text(
    schemacpp::tools_diagnostic<^^lamp_tools, harnesscpp::ToolCallContext>(
        "harnesscpp::ToolRegistry::add"),
    "harnesscpp::ToolRegistry::add<^^lamp_tools>(): lamp_tools::brightness carries "
    "schemacpp::tool, which applies to functions"));

static_assert(has_text(
    schemacpp::tools_diagnostic<^^lamp_tools::dim, harnesscpp::ToolCallContext>(
        "harnesscpp::ToolRegistry::add"),
    "lamp_tools::dim has the unnamed parameter 2; an argument synthesized from a "
    "parameter is named after it"));

static_assert(has_text(
    schemacpp::tools_diagnostic<^^lamp_tools::rename, harnesscpp::ToolCallContext>(
        "harnesscpp::ToolRegistry::add"),
    "lamp_tools::rename has parameter `name` of type"));

static_assert(has_text(
    schemacpp::toolbox_diagnostic<BadResultLamp, harnesscpp::ToolCallContext>(),
    "BadResultLamp::describe returns const char*, which is not void, "
    "schemacpp::Status, a SupportedValue, or a Result of one"));

static_assert(has_text(
    harnesscpp::detail::owned_toolbox_diagnostic<DupLamp>(),
    "bool DupLamp::toggle() and bool DupLamp::switch_off() are both tools named "
    "\"toggle\""));

static_assert(has_text(
    harnesscpp::detail::owned_toolbox_diagnostic<Lamp&>(),
    "Lamp is passed as an lvalue: ToolRegistry::add(Toolbox&&) takes ownership of a "
    "toolbox"));

static_assert(has_text(
    schemacpp::tool_arguments_diagnostic<int>(),
    "int does not satisfy schemacpp::ToolArguments: int is not a plain aggregate"));

// One argument that add() cannot adopt refuses the whole call, wherever it stands and
// whatever it is. tests/tools/compile_fail checks what the compiler then says.
template <typename Second>
concept adopted_second =
    requires(harnesscpp::ToolRegistry& registry, schemacpp::BoundTool<> first,
             Second&& second, schemacpp::ToolSet<> third) {
      registry.add(std::move(first), std::forward<Second>(second), std::move(third));
    };
static_assert(adopted_second<schemacpp::BoundTool<harnesscpp::ToolCallContext>>);
static_assert(!adopted_second<schemacpp::BoundTool<harnesscpp::ToolCallContext>&>);
static_assert(!adopted_second<const schemacpp::BoundTool<>>);
static_assert(!adopted_second<std::vector<schemacpp::BoundTool<>>&>);
static_assert(!adopted_second<schemacpp::ToolSet<>&>);
static_assert(!adopted_second<schemacpp::BoundTool<int>>);
static_assert(!adopted_second<std::vector<schemacpp::BoundTool<int>>>);
static_assert(!adopted_second<schemacpp::ToolSet<int>>);
static_assert(!adopted_second<Lamp>);

// Deferred reflected handlers: valid signatures pass and invalid signatures produce
// readable diagnostics naming what is wrong.
struct StrictIncompatibleArgs {
  std::map<std::string, std::int32_t> counts;
};

struct DeferredMutableHandler {
  int calls{};
  void operator()(Arguments, harnesscpp::ToolReply<int>) { ++calls; }
};

struct DeferredNonVoidHandler {
  int operator()(Arguments, harnesscpp::ToolReply<int>) const { return 1; }
};

struct DeferredWrongOrderHandler {
  void operator()(Arguments, const harnesscpp::ToolCallContext&,
                  harnesscpp::ToolReply<int>) const {}
};

struct DeferredLrefReplyHandler {
  void operator()(Arguments, harnesscpp::ToolReply<int>&) const {}
};

struct DeferredConstLrefReplyHandler {
  void operator()(Arguments, const harnesscpp::ToolReply<int>&) const {}
};

struct DeferredMissingReplyHandler {
  void operator()(Arguments) const {}
};

struct DeferredGenericHandler {
  template <typename Reply> void operator()(Arguments, Reply) const {}
};

inline void deferred_free_fn(Arguments, harnesscpp::ToolReply<void>) {}
inline void deferred_ctx_fn(const harnesscpp::ToolCallContext&, Arguments,
                            harnesscpp::ToolReply<schemacpp::Json>&&) {}

static_assert(harnesscpp::detail::deferred_handler_diagnostic<
                  decltype(&deferred_free_fn), Arguments>()
                  .empty());
static_assert(harnesscpp::detail::deferred_handler_diagnostic<
                  decltype(&deferred_ctx_fn), Arguments>()
                  .empty());
static_assert(harnesscpp::detail::deferred_handler_diagnostic<
                  decltype([](Arguments, harnesscpp::ToolReply<int>) {}), Arguments>()
                  .empty());
static_assert(harnesscpp::detail::deferred_handler_diagnostic<
                  decltype([](const harnesscpp::ToolCallContext&, const Arguments&,
                              harnesscpp::ToolReply<std::string>) {}),
                  Arguments>()
                  .empty());

static_assert(
    has_text(harnesscpp::detail::deferred_handler_diagnostic<
                 decltype([](UnsupportedArguments, harnesscpp::ToolReply<int>) {}),
                 UnsupportedArguments>(),
             "does not satisfy schemacpp::ToolArguments: "
             "UnsupportedArguments::value: char is a character type"));

static_assert(
    has_text(harnesscpp::detail::deferred_handler_diagnostic<
                 decltype([](StrictIncompatibleArgs, harnesscpp::ToolReply<int>) {}),
                 StrictIncompatibleArgs, schemacpp::SchemaMode::strict>(),
             "StrictIncompatibleArgs has no strict schema: "
             "StrictIncompatibleArgs::counts"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredMutableHandler, Arguments>(),
                       "a handler is called as const, so its call operator must be "
                       "const"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredNonVoidHandler, Arguments>(),
                       "a deferred tool handler must return void and resolve through"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredWrongOrderHandler, Arguments>(),
                       "a context parameter must come first"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredLrefReplyHandler, Arguments>(),
                       "harnesscpp::ToolReply<T> is move-only and must be taken by "
                       "non-const value or rvalue reference"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredConstLrefReplyHandler, Arguments>(),
                       "harnesscpp::ToolReply<T> is move-only and must be taken by "
                       "non-const value or rvalue reference"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredMissingReplyHandler, Arguments>(),
                       "last parameter must be harnesscpp::ToolReply<T>"));

static_assert(has_text(harnesscpp::detail::deferred_handler_diagnostic<
                           DeferredGenericHandler, Arguments>(),
                       "expected a non-overloaded, non-generic callable"));
