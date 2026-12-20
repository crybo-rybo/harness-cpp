#include <harnesscpp/tool_registry.hpp>

// A single bound tool is adopted only as an rvalue, as a batch is.
void register_tool(harnesscpp::ToolRegistry& registry,
                   schemacpp::BoundTool<harnesscpp::ToolCallContext>& tool) {
  const auto status = registry.add(tool);
  (void)status;
}
