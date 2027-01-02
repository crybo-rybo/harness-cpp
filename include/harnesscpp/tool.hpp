#pragma once

#if !defined(__cpp_impl_reflection)
#error "harness-cpp requires a compiler implementing P2996 (GCC 16.2 or newer)"
#endif

#include <cstddef>
#include <cstdint>
#include <harnesscpp/error.hpp>
#include <meta>
#include <schemacpp/decode_options.hpp>
#include <schemacpp/diagnostics.hpp>
#include <schemacpp/json.hpp>
#include <schemacpp/tools.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp {

/// Identity of the tool call a reflected function is servicing.
///
/// A tool function that needs call metadata may take `const ToolCallContext&` as its
/// leading parameter. Both string views are borrowed for the invocation only.
struct ToolCallContext {
  /// Provider-assigned identifier of this call.
  std::string_view call_id{};
  /// Registered name of the tool being invoked.
  std::string_view tool_name{};
  /// One-based tool round within the current Agent::run().
  std::uint32_t round{};
  /// Zero-based position of this call in its round's batch.
  std::uint32_t index{};
};

namespace detail {

struct RegisteredTool {
  std::string name{};
  std::string description{};
  schemacpp::Json input_schema{};
  bool strict{false};
  schemacpp::ToolFunction<ToolCallContext> invoke{};
};

} // namespace detail

/// Additive registry of reflected model-callable C++ functions.
///
/// Register functions annotated with `[[= schemacpp::tool{"..."}]]` (or a whole
/// namespace of them) via `add<^^function>()`. Every registration call is atomic:
/// duplicate or invalid names reject the entire batch without changing the registry.
/// Do not mutate a registry while an Agent::run() using it is active.
class ToolRegistry final {
public:
  ToolRegistry() = default;
  ~ToolRegistry() = default;

  ToolRegistry(ToolRegistry&&) noexcept = default;
  ToolRegistry& operator=(ToolRegistry&&) noexcept = default;

  ToolRegistry(const ToolRegistry&) = delete;
  ToolRegistry& operator=(const ToolRegistry&) = delete;

  /// Registers one annotated function, or every annotated function declared directly
  /// in a namespace, using C++26 reflection and schema-cpp.
  ///
  /// @tparam Entity Reflection of a tool function, static member function, or
  /// namespace.
  /// @tparam Mode Schema mode for each tool. `strict` also sends `"strict":true` to
  /// providers.
  /// @tparam Tools Leave defaulted; encodes this translation unit's declaration view
  /// so multi-TU builds preserve each unit's declarations regardless of link order.
  /// @param options Optional schema-cpp argument decoding overrides (strict by
  /// default).
  template <std::meta::info Entity,
            schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard,
            typename Tools = typename[:schemacpp::tools_of(Entity, ^^ToolCallContext):]>
  [[nodiscard]] Status add(schemacpp::DecodeOptions options = {});

  [[nodiscard]] std::size_t size() const noexcept { return tools_.size(); }
  [[nodiscard]] bool empty() const noexcept { return tools_.empty(); }
  [[nodiscard]] bool contains(std::string_view name) const noexcept;
  [[nodiscard]] std::vector<std::string> names() const;

  /// Exports registered tool contracts as a version-1 JSON manifest.
  [[nodiscard]] Result<schemacpp::Json> to_json() const;

private:
  [[nodiscard]] Status
  add_bound(std::vector<schemacpp::BoundTool<ToolCallContext>> batch, bool strict);

  std::vector<detail::RegisteredTool> tools_{};

  friend std::span<const detail::RegisteredTool>
  tool_entries(const ToolRegistry& registry) noexcept;
};

namespace detail {

[[nodiscard]] inline std::span<const RegisteredTool>
registered_tools(const ToolRegistry& registry) noexcept {
  return tool_entries(registry);
}

} // namespace detail

template <std::meta::info Entity, schemacpp::SchemaMode Mode, typename Tools>
Status ToolRegistry::add(const schemacpp::DecodeOptions options) {
  constexpr std::string_view problem =
      schemacpp::tools_diagnostic<Entity, ToolCallContext>(
          "harnesscpp::ToolRegistry::add");
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    auto bound = schemacpp::bind<Entity, Mode, ToolCallContext, Tools>(options);
    if constexpr (std::same_as<decltype(bound),
                               schemacpp::BoundTool<ToolCallContext>>) {
      std::vector<schemacpp::BoundTool<ToolCallContext>> batch;
      batch.push_back(std::move(bound));
      return add_bound(std::move(batch), Mode == schemacpp::SchemaMode::strict);
    } else {
      return add_bound(std::move(bound), Mode == schemacpp::SchemaMode::strict);
    }
  }
}

} // namespace harnesscpp
