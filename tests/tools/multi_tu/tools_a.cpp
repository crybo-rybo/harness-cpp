#include "inventory.hpp"

#include <cstdint>
#include <string>

namespace inventory_tools {
[[= schemacpp::tool{"Only unit A declares this tool"}]] inline std::string only_a() {
  return "a";
}
} // namespace inventory_tools

namespace echo_tools {
[[= schemacpp::tool{"Echo a count"}]] std::int32_t echo(std::int32_t count);
} // namespace echo_tools

harnesscpp::Status register_inventory_from_a(harnesscpp::ToolRegistry& registry) {
  return registry.add<^^inventory_tools>();
}

harnesscpp::Status register_echo_from_a(harnesscpp::ToolRegistry& registry) {
  return registry.add<^^echo_tools::echo>();
}
