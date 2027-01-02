#include <harness/tool.hpp>

[[= schemacpp::tool{"Unsupported char parameter"}]] int bad_tool(char value) {
  return value;
}

void register_tools(harness::ToolRegistry& registry) {
  const auto status = registry.add<^^bad_tool>();
  (void)status;
}
