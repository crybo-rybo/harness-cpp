#pragma once

#include <cstddef>
#include <harnesscpp/error.hpp>
#include <harnesscpp/message.hpp>
#include <harnesscpp/tool.hpp>
#include <schemacpp/error.hpp>
#include <span>
#include <string>
#include <string_view>

namespace harnesscpp::detail {

inline constexpr std::string_view handler_failed_message =
    "tool handler returned an error";

// Formats a schemacpp codec failure as a harness-cpp diagnostic about `subject`.
[[nodiscard]] inline std::string describe_codec_failure(const std::string_view subject,
                                                        const schemacpp::Error& error) {
  std::string text{subject};
  text.append(error.message.starts_with('$') ? " at " : ": ").append(error.message);
  return text;
}

[[nodiscard]] const RegisteredTool* find_tool(std::span<const RegisteredTool> tools,
                                              std::string_view name) noexcept;

// Builds a bounded model-visible error ToolResultBlock.
[[nodiscard]] Result<ToolResultBlock> error_result(const ToolCallBlock& call,
                                                   std::string_view message,
                                                   std::size_t max_result_bytes);

// Dispatches a validated tool call on the caller's thread.
[[nodiscard]] Result<ToolResultBlock>
dispatch_tool(std::span<const RegisteredTool> tools, const ToolCallBlock& call,
              const ToolCallContext& context, std::size_t max_result_bytes);

} // namespace harnesscpp::detail
