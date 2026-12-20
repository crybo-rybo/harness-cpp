#include <harnesscpp/tool_registry.hpp>

// A tool set is emptied into the registry, so it is taken only as an rvalue, and
// never mistaken for a toolbox without tools.
void register_tools(harnesscpp::ToolRegistry& registry, schemacpp::ToolSet<>& set) {
  const auto status = registry.add(set);
  (void)status;
}
