#include <harnesscpp/tool_registry.hpp>

struct OtherContext {};

// The registry has a ToolCallContext to give, so it cannot call a tool that was
// bound for another context.
void register_tools(harnesscpp::ToolRegistry& registry, schemacpp::BoundTool<> tool,
                    std::vector<schemacpp::BoundTool<OtherContext>> tools) {
  const auto status = registry.add(std::move(tool), std::move(tools));
  (void)status;
}
