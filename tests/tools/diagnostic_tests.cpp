#include <cstddef>
#include <cstdint>
#include <scry/tool_registry.hpp>
#include <scrydantic/diagnostics.hpp>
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
  int operator()(Arguments, const scry::ToolCallContext&) const { return 0; }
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
[[= scrydantic::tool{"Switch the lamp on"}]] inline bool switch_on() { return true; }
[[= scrydantic::tool{"Brightness"}]] inline int brightness = 3;
[[= scrydantic::tool{"Dim the lamp"}]] inline bool dim(std::int32_t level,
                                                       std::int32_t) {
  return level > 0;
}
[[= scrydantic::tool{"Rename the lamp"}]] inline bool rename(std::string& name) {
  return !name.empty();
}
} // namespace lamp_tools

struct BadResultLamp {
  [[= scrydantic::tool{"Describe the lamp"}]] const char* describe() const {
    return "lit";
  }
};

struct DupLamp {
  [[= scrydantic::tool{"Switch the lamp on"}]] bool toggle() { return true; }
  [[ = scrydantic::tool{"Switch the lamp off"},
     = scrydantic::name{"toggle"} ]] bool switch_off() {
    return false;
  }
};

struct Lamp {
  bool lit{};
  [[= scrydantic::tool{"Toggle the lamp"}]] bool toggle() { return lit = !lit; }
};

static_assert(has_text(
    scrydantic::tool_handler_diagnostic<UnsupportedArgHandler, UnsupportedArguments,
                                        scry::ToolCallContext>(),
    "does not satisfy scrydantic::ToolArguments: "
    "UnsupportedArguments::value: char is a character type"));

static_assert(has_text(
    scrydantic::tool_handler_diagnostic<WrongOrderHandler, Arguments,
                                        scry::ToolCallContext>(),
    "is not invocable as (Arguments) or as (const scry::ToolCallContext&, Arguments)"));

static_assert(
    has_text(scrydantic::tool_handler_diagnostic<MutableHandler, Arguments,
                                                 scry::ToolCallContext>(),
             "a handler is called as const, so its call operator must be const"));

static_assert(
    has_text(scrydantic::toolbox_diagnostic<EmptyLamp, scry::ToolCallContext>(),
             "EmptyLamp does not satisfy scrydantic::Toolbox: EmptyLamp declares no "
             "function annotated with scrydantic::tool"));

static_assert(
    has_text(scrydantic::tools_diagnostic<^^lamp_tools, scry::ToolCallContext>(
                 "scry::ToolRegistry::add"),
             "scry::ToolRegistry::add<^^lamp_tools>(): lamp_tools::brightness carries "
             "scrydantic::tool, which applies to functions"));

static_assert(has_text(
    scrydantic::tools_diagnostic<^^lamp_tools::dim, scry::ToolCallContext>(
        "scry::ToolRegistry::add"),
    "lamp_tools::dim has the unnamed parameter 2; an argument synthesized from a "
    "parameter is named after it"));

static_assert(
    has_text(scrydantic::tools_diagnostic<^^lamp_tools::rename, scry::ToolCallContext>(
                 "scry::ToolRegistry::add"),
             "lamp_tools::rename has parameter `name` of type"));

static_assert(
    has_text(scrydantic::toolbox_diagnostic<BadResultLamp, scry::ToolCallContext>(),
             "BadResultLamp::describe returns const char*, which is not void, "
             "scrydantic::Status, a SupportedValue, or a Result of one"));

static_assert(has_text(
    scry::detail::owned_toolbox_diagnostic<DupLamp>(),
    "bool DupLamp::toggle() and bool DupLamp::switch_off() are both tools named "
    "\"toggle\""));

static_assert(has_text(
    scry::detail::owned_toolbox_diagnostic<Lamp&>(),
    "Lamp is passed as an lvalue: ToolRegistry::add(Toolbox&&) takes ownership of a "
    "toolbox"));

static_assert(has_text(
    scrydantic::tool_arguments_diagnostic<int>(),
    "int does not satisfy scrydantic::ToolArguments: int is not a plain aggregate"));

template <typename Bound>
concept addable_as_lvalue =
    requires(scry::ToolRegistry& registry, Bound& bound) { registry.add(bound); };

template <typename Bound>
concept addable_as_rvalue = requires(scry::ToolRegistry& registry, Bound&& bound) {
  registry.add(std::move(bound));
};

static_assert(!addable_as_lvalue<scrydantic::BoundTool<>>);
static_assert(!addable_as_lvalue<std::vector<scrydantic::BoundTool<>>>);
static_assert(!addable_as_lvalue<scrydantic::ToolSet<>>);
static_assert(!addable_as_lvalue<scrydantic::BoundTool<scry::ToolCallContext>>);
static_assert(
    !addable_as_lvalue<std::vector<scrydantic::BoundTool<scry::ToolCallContext>>>);
static_assert(!addable_as_lvalue<scrydantic::ToolSet<scry::ToolCallContext>>);

static_assert(addable_as_rvalue<scrydantic::BoundTool<>>);
static_assert(addable_as_rvalue<std::vector<scrydantic::BoundTool<>>>);
static_assert(addable_as_rvalue<scrydantic::ToolSet<>>);
static_assert(addable_as_rvalue<scrydantic::BoundTool<scry::ToolCallContext>>);
static_assert(
    addable_as_rvalue<std::vector<scrydantic::BoundTool<scry::ToolCallContext>>>);
static_assert(addable_as_rvalue<scrydantic::ToolSet<scry::ToolCallContext>>);
