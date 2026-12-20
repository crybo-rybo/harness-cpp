#include <harnesscpp/tool_registry.hpp>

namespace lamp_tools {
[[= schemacpp::tool{"Toggle the lamp"}]] inline bool toggle() { return true; }
} // namespace lamp_tools

// Bound tools hold move-only handlers, so the registry adopts a batch only as an
// rvalue rather than failing to copy it.
void register_tools(harnesscpp::ToolRegistry& registry) {
  auto tools = schemacpp::bind<^^lamp_tools>();
  const auto status = registry.add(tools);
  (void)status;
}
