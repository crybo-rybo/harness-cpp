#include <scry/tool_registry.hpp>

// A single bound tool is adopted only as an rvalue, as a batch is.
void register_tool(scry::ToolRegistry& registry,
                   schemacpp::BoundTool<scry::ToolCallContext>& tool) {
  const auto status = registry.add(tool);
  (void)status;
}
