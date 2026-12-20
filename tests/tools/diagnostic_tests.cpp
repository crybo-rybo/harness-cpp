#include <cstddef>
#include <cstdint>
#include <harnesscpp/tool_registry.hpp>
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

template <typename Bound>
concept addable_as_lvalue =
    requires(harnesscpp::ToolRegistry& registry, Bound& bound) { registry.add(bound); };

template <typename Bound>
concept addable_as_rvalue = requires(harnesscpp::ToolRegistry& registry,
                                     Bound&& bound) { registry.add(std::move(bound)); };

static_assert(!addable_as_lvalue<schemacpp::BoundTool<>>);
static_assert(!addable_as_lvalue<std::vector<schemacpp::BoundTool<>>>);
static_assert(!addable_as_lvalue<schemacpp::ToolSet<>>);
static_assert(!addable_as_lvalue<schemacpp::BoundTool<harnesscpp::ToolCallContext>>);
static_assert(
    !addable_as_lvalue<std::vector<schemacpp::BoundTool<harnesscpp::ToolCallContext>>>);
static_assert(!addable_as_lvalue<schemacpp::ToolSet<harnesscpp::ToolCallContext>>);

static_assert(addable_as_rvalue<schemacpp::BoundTool<>>);
static_assert(addable_as_rvalue<std::vector<schemacpp::BoundTool<>>>);
static_assert(addable_as_rvalue<schemacpp::ToolSet<>>);
static_assert(addable_as_rvalue<schemacpp::BoundTool<harnesscpp::ToolCallContext>>);
static_assert(
    addable_as_rvalue<std::vector<schemacpp::BoundTool<harnesscpp::ToolCallContext>>>);
static_assert(addable_as_rvalue<schemacpp::ToolSet<harnesscpp::ToolCallContext>>);
