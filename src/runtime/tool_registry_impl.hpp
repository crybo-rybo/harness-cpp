#pragma once

#include "core/model.hpp"

#include <concepts>
#include <functional>
#include <harnesscpp/tool_registry.hpp>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {

// Internal handler shape stored by ToolRegistry and invoked at dispatch time.
// Borrowing the argument JSON lets reflected tools decode directly from the
// call block's text without copying it, while dynamic handlers receive a copy
// only when invoked.
using DispatchedToolHandler = std::move_only_function<Result<schemacpp::Json>(
    const ToolCallContext&, const schemacpp::Json&)>;

struct RegisteredTool final {
  ToolDefinition definition{};
  // Snapshots share registrations as const, and calling a
  // move_only_function is non-const. Handlers only ever run on the host thread,
  // inside update().
  mutable DispatchedToolHandler handler{};
};

// Registrations store one handler shape so dispatch has one call path. Dynamic
// handlers copy the argument JSON only when invoked; reflected failures (whether
// the handler's own or the codec's) carry no category from schemacpp and become
// ErrorCategory::tool with host and model texts unchanged. Empty handlers stay
// empty so registration rejects them.
template <typename Handler>
[[nodiscard]] DispatchedToolHandler adapt_handler(Handler handler) {
  if (!handler) {
    return {};
  }
  return DispatchedToolHandler{
      [inner = std::move(handler)](
          const ToolCallContext& context,
          const schemacpp::Json& input) mutable -> Result<schemacpp::Json> {
        if constexpr (std::same_as<Handler, ToolHandler>) {
          return inner(input);
        } else if constexpr (std::same_as<Handler, ContextualToolHandler>) {
          return inner(context, input);
        } else if constexpr (std::same_as<Handler, schemacpp::ToolFunction<>>) {
          return inner(std::string_view{input.text})
              .transform_error(
                  [](schemacpp::Error error) { return tool_error(std::move(error)); });
        } else if constexpr (std::same_as<Handler,
                                          schemacpp::ToolFunction<ToolCallContext>>) {
          return inner(context, std::string_view{input.text})
              .transform_error(
                  [](schemacpp::Error error) { return tool_error(std::move(error)); });
        } else {
          static_assert(false, "unsupported handler type for adapt_handler");
        }
      }};
}

using ToolRegistrationPtr = std::shared_ptr<const RegisteredTool>;
using ToolSnapshot = std::vector<ToolRegistrationPtr>;
using FrozenToolEntries = std::shared_ptr<const ToolSnapshot>;

// The registrations and the schemas derived from them, frozen together so a
// turn can share both without copying. Rebuilt lazily on the first send after a
// registration, so a rejected send never pays for the rebuild.
struct FrozenToolSnapshot {
  FrozenToolEntries entries{};
  SchemaSnapshot schemas{};
};

/// The registration named `name`, or nullptr.
[[nodiscard]] const RegisteredTool*
find_tool(std::span<const ToolRegistrationPtr> tools, std::string_view name) noexcept;

} // namespace harnesscpp::detail

namespace harnesscpp {

class ToolRegistry::Impl final {
public:
  // Validates every entry, then inserts all of them or none: names must be
  // distinct from each other and from every registration already present.
  [[nodiscard]] Status add(std::span<detail::RegisteredTool> entries);
  [[nodiscard]] detail::FrozenToolSnapshot snapshot();
  [[nodiscard]] const detail::ToolSnapshot& entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] std::span<const ToolDefinition> definitions() const noexcept {
    return definitions_;
  }

private:
  detail::ToolSnapshot entries_{};
  std::vector<ToolDefinition> definitions_{};
  detail::FrozenToolSnapshot frozen_{};
};

} // namespace harnesscpp

namespace harnesscpp::detail {

/// Reaches the registry's implementation from the runtime without exposing it
/// on the public surface. Only a Harness needs this; hosts use ToolRegistry.
class ToolRegistryAccess final {
public:
  /// Reports whether the registry is active (not moved-from).
  [[nodiscard]] static bool active(const ToolRegistry& tools) noexcept;

  /// Restores an inactive (moved-from) registry to an empty active one, so a
  /// Harness handed such a registry still offers a usable tools().
  static void ensure_active(ToolRegistry& tools);

  /// Borrows the currently registered tool entries without freezing a snapshot.
  [[nodiscard]] static std::span<const ToolRegistrationPtr>
  entries(const ToolRegistry& tools) noexcept;

  /// Borrows the currently registered tool definitions without freezing a snapshot.
  [[nodiscard]] static std::span<const ToolDefinition>
  definitions(const ToolRegistry& tools) noexcept;

  /// Freezes the registrations and derived schemas for one accepted turn.
  /// @param tools Active registry; ensure_active() runs first.
  /// @return The shared snapshot.
  [[nodiscard]] static FrozenToolSnapshot snapshot(ToolRegistry& tools);
};

} // namespace harnesscpp::detail
