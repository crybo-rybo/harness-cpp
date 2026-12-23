#include "runtime/tool_dispatch.hpp"

#include "kernel/error.hpp"
#include "kernel/json_text.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {
namespace {

// Conversation::to_json() embeds each tool result five levels down
// (document -> messages -> message -> content -> block -> result). Keeping
// handler results within this bound guarantees committed history can be saved.
constexpr std::size_t max_tool_result_depth = schemacpp::max_json_depth - 5;

[[nodiscard]] Error oversized_result() {
  return make_error(ErrorCategory::resource_limit,
                    "tool result exceeds the configured byte limit");
}

[[nodiscard]] Result<ToolResultBlock>
successful_result(const ToolCallBlock& call, const schemacpp::Json& value,
                  const std::size_t max_result_bytes) {
  // Canonicalizing parses and re-serializes, so rejecting an already-oversized
  // payload here keeps an unbounded handler return from being parsed at all.
  if (value.text.size() > max_result_bytes) {
    return std::unexpected(oversized_result());
  }
  auto parsed = schemacpp::JsonView::parse(value.text);
  if (!parsed) {
    // Keep host JSON and parser diagnostics out of the model's reply.
    return error_result(call, "tool handler returned invalid JSON", max_result_bytes);
  }
  if (parsed->depth() > max_tool_result_depth) {
    return error_result(call, "tool handler returned JSON nested too deeply",
                        max_result_bytes);
  }
  auto canonical = parsed->to_json();
  if (canonical.text.size() > max_result_bytes) {
    return std::unexpected(oversized_result());
  }
  return ToolResultBlock{
      .tool_call_id = call.id,
      .result = std::move(canonical),
  };
}

// The model already received every registered name in the request's tool list, so
// naming them back is a reminder rather than a disclosure. They are sorted, so the
// text does not depend on the order of registration.
[[nodiscard]] std::string unknown_tool_message(const ToolSnapshot& snapshot,
                                               const std::string_view requested) {
  std::vector<std::string_view> names;
  names.reserve(snapshot.size());
  for (const auto& registration : snapshot) {
    names.emplace_back(registration->definition.name);
  }
  std::ranges::sort(names);
  return schemacpp::unknown_tool_error(requested, names).model_message;
}

// What the host is told when a handler throws, staged as schemacpp::ToolSet::invoke
// stages it. The empty model_message keeps the exception's text from the model.
[[nodiscard]] Error handler_exception(const std::exception& thrown) {
  auto error = make_error(ErrorCategory::tool,
                          std::string{"uncaught exception: "}.append(thrown.what()));
  error.tool_stage = schemacpp::ErrorStage::exception;
  return error;
}

[[nodiscard]] Result<ToolResultBlock>
dispatch_tool_handler(DispatchedToolHandler& handler, const ToolCallBlock& call,
                      const ToolCallContext& context,
                      const std::size_t max_result_bytes,
                      std::optional<Error>* const handler_error) {
  auto invoked = invoke_host_callable([&]() -> Result<schemacpp::Json> {
    try {
      return handler(context, call.arguments);
    } catch (const std::exception& thrown) {
      return std::unexpected(handler_exception(thrown));
    }
  });
  if (!invoked) {
    return error_result(call, handler_failed_message, max_result_bytes);
  }
  if (!*invoked) {
    // Only text the handler deliberately published travels on; `message` and any
    // exception text stay on the host side of the boundary.
    auto result = error_result(call,
                               invoked->error().model_message.empty()
                                   ? handler_failed_message
                                   : std::string_view{invoked->error().model_message},
                               max_result_bytes);
    if (handler_error != nullptr) {
      *handler_error = std::move(invoked->error());
    }
    return result;
  }
  return successful_result(call, **invoked, max_result_bytes);
}

} // namespace

Result<ToolResultBlock> error_result(const ToolCallBlock& call,
                                     const std::string_view message,
                                     const std::size_t max_result_bytes) {
  auto payload = make_json_error_object(message);
  if (payload.text.size() > max_result_bytes) {
    payload = make_json_error_object("tool execution failed");
  }
  if (payload.text.size() > max_result_bytes) {
    return std::unexpected(
        make_error(ErrorCategory::resource_limit,
                   "tool error result exceeds the configured byte limit"));
  }
  return ToolResultBlock{
      .tool_call_id = call.id,
      .result = std::move(payload),
      .is_error = true,
  };
}

Result<ToolResultBlock> dispatch_tool(const ToolSnapshot& snapshot,
                                      const ToolCallBlock& call,
                                      const ToolCallContext& context,
                                      const std::size_t max_result_bytes,
                                      std::optional<Error>* const handler_error) {
  const auto* const registration = find_tool(snapshot, call.name);
  if (registration == nullptr) {
    return error_result(call, unknown_tool_message(snapshot, call.name),
                        max_result_bytes);
  }
  return dispatch_tool_handler(registration->handler, call, context, max_result_bytes,
                               handler_error);
}

} // namespace harnesscpp::detail
