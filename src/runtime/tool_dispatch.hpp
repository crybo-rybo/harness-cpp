#pragma once

#include "core/model.hpp"
#include "runtime/tool_registry_impl.hpp"

#include <cstddef>
#include <functional>
#include <harnesscpp/error.hpp>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace harnesscpp::detail {

// What the model is told when a handler fails without publishing its own text,
// including when it throws. A throwing admission hook is told the same, so the
// model cannot tell the two apart.
inline constexpr std::string_view handler_failed_message =
    "tool handler returned an error";

// Invokes a host-supplied callable and swallows any escaping exception,
// returning std::nullopt when it throws so exception details never cross back
// to the model.
template <typename Fn>
[[nodiscard]] auto invoke_host_callable(Fn&& fn) noexcept
    -> std::optional<std::invoke_result_t<Fn>> {
  try {
    return std::invoke(std::forward<Fn>(fn));
  } catch (...) {
    return std::nullopt;
  }
}

// The model-visible error result for a call that produced no usable handler
// value: a refusal, a failed handler, invalid handler JSON, or an unknown tool.
// Falls back to a fixed text and then to a framework failure when the message
// itself will not fit.
[[nodiscard]] Result<ToolResultBlock> error_result(const ToolCallBlock& call,
                                                   std::string_view message,
                                                   std::size_t max_result_bytes);

// Runs the call's handler. When the handler returns an error or throws a
// std::exception and `handler_error` is not null, the error is also kept there for
// the host.
[[nodiscard]] Result<ToolResultBlock>
dispatch_tool(std::span<const ToolRegistrationPtr> tools, const ToolCallBlock& call,
              const ToolCallContext& context, std::size_t max_result_bytes,
              std::optional<Error>* handler_error = nullptr);

} // namespace harnesscpp::detail
