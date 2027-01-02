#include "error.hpp"
#include "json_text.hpp"
#include "tool_internal.hpp"

#include <algorithm>
#include <cstddef>
#include <harnesscpp/tool.hpp>
#include <iterator>
#include <schemacpp/codec.hpp>
#include <schemacpp/error.hpp>
#include <schemacpp/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp {
namespace {

// Keep tool results within schemacpp's JSON depth bound when embedded in requests.
constexpr std::size_t max_tool_result_depth = schemacpp::max_json_depth - 5;

struct ToolManifestEntry {
  std::string_view name;
  std::string_view description;
  const schemacpp::Json& input_schema;
};

struct ToolManifest {
  std::vector<ToolManifestEntry> tools;
  schemacpp::literal<1> version{};
};

[[nodiscard]] std::unexpected<Error> invalid_arg(std::string message) {
  return std::unexpected(
      detail::make_error(ErrorCategory::invalid_argument, std::move(message)));
}

[[nodiscard]] Error oversized_result() {
  return detail::make_error(ErrorCategory::resource_limit,
                            "tool result exceeds the configured byte limit");
}

[[nodiscard]] Result<ToolResultBlock>
successful_result(const ToolCallBlock& call, const schemacpp::Json& value,
                  const std::size_t max_result_bytes) {
  if (value.text.size() > max_result_bytes) {
    return std::unexpected(oversized_result());
  }
  auto parsed = schemacpp::JsonView::parse(value.text);
  if (!parsed) {
    return detail::error_result(call, "tool handler returned invalid JSON",
                                max_result_bytes);
  }
  if (parsed->depth() > max_tool_result_depth) {
    return detail::error_result(call, "tool handler returned JSON nested too deeply",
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

[[nodiscard]] std::string
unknown_tool_message(const std::span<const detail::RegisteredTool> tools,
                     const std::string_view requested) {
  std::vector<std::string_view> names;
  names.reserve(tools.size());
  for (const auto& entry : tools) {
    names.emplace_back(entry.name);
  }
  std::ranges::sort(names);
  return schemacpp::unknown_tool_error(requested, names).model_message;
}

} // namespace

std::span<const detail::RegisteredTool>
tool_entries(const ToolRegistry& registry) noexcept {
  return registry.tools_;
}

Status ToolRegistry::add_bound(std::vector<schemacpp::BoundTool<ToolCallContext>> batch,
                               const bool strict) {
  std::vector<detail::RegisteredTool> staged;
  staged.reserve(batch.size());
  for (auto& bound : batch) {
    if (bound.name.empty()) {
      return invalid_arg("tool name must not be empty");
    }
    if (!bound.invoke) {
      return invalid_arg("tool handler must not be empty");
    }
    auto schema = detail::compact_schema(bound.input_schema.text, "tool input schema");
    if (!schema) {
      return std::unexpected(std::move(schema.error()));
    }
    if (detail::find_tool(tools_, bound.name) != nullptr) {
      return invalid_arg("a tool named \"" + bound.name + "\" is already registered");
    }
    if (detail::find_tool(staged, bound.name) != nullptr) {
      return invalid_arg("a tool named \"" + bound.name +
                         "\" appears twice in one registration");
    }
    staged.push_back(detail::RegisteredTool{
        .name = std::move(bound.name),
        .description = std::move(bound.description),
        .input_schema = std::move(*schema),
        .strict = strict,
        .invoke = std::move(bound.invoke),
    });
  }

  tools_.reserve(tools_.size() + staged.size());
  std::ranges::move(staged, std::back_inserter(tools_));
  return {};
}

bool ToolRegistry::contains(const std::string_view name) const noexcept {
  return detail::find_tool(tools_, name) != nullptr;
}

std::vector<std::string> ToolRegistry::names() const {
  std::vector<std::string> registered;
  registered.reserve(tools_.size());
  for (const auto& entry : tools_) {
    registered.push_back(entry.name);
  }
  return registered;
}

Result<schemacpp::Json> ToolRegistry::to_json() const {
  ToolManifest manifest{};
  manifest.tools.reserve(tools_.size());
  for (const auto& entry : tools_) {
    manifest.tools.push_back(ToolManifestEntry{
        .name = entry.name,
        .description = entry.description,
        .input_schema = entry.input_schema,
    });
  }
  auto encoded =
      schemacpp::encode(manifest, {.json = schemacpp::JsonSpelling::verbatim});
  if (!encoded) {
    return std::unexpected(detail::make_error(
        ErrorCategory::invalid_state,
        detail::describe_codec_failure("Tool manifest", encoded.error())));
  }
  return std::move(*encoded);
}

namespace detail {

const RegisteredTool* find_tool(const std::span<const RegisteredTool> tools,
                                const std::string_view name) noexcept {
  const auto found = std::ranges::find_if(
      tools, [name](const auto& entry) { return entry.name == name; });
  return found == tools.end() ? nullptr : &*found;
}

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

Result<ToolResultBlock> dispatch_tool(const std::span<const RegisteredTool> tools,
                                      const ToolCallBlock& call,
                                      const ToolCallContext& context,
                                      const std::size_t max_result_bytes) {
  const auto* const entry = find_tool(tools, call.name);
  if (entry == nullptr) {
    return error_result(call, unknown_tool_message(tools, call.name), max_result_bytes);
  }
  schemacpp::Result<schemacpp::Json> invoked;
  try {
    invoked = entry->invoke(context, std::string_view{call.arguments.text});
  } catch (...) {
    return error_result(call, handler_failed_message, max_result_bytes);
  }
  if (!invoked) {
    const auto message = invoked.error().model_message.empty()
                             ? handler_failed_message
                             : std::string_view{invoked.error().model_message};
    return error_result(call, message, max_result_bytes);
  }
  return successful_result(call, *invoked, max_result_bytes);
}

} // namespace detail
} // namespace harnesscpp
