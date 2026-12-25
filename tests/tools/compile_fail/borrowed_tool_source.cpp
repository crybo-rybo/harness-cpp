#include <harnesscpp/tool_registry.hpp>

// Bound tools hold move-only handlers, so the registry adopts a source only as an
// rvalue, in a later position as in the first.
void register_tools(harnesscpp::ToolRegistry& registry, schemacpp::BoundTool<> tool,
                    schemacpp::ToolSet<harnesscpp::ToolCallContext>& set) {
  const auto status = registry.add(std::move(tool), set);
  (void)status;
}
