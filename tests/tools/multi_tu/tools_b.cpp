#include "inventory.hpp"

#include <cstdint>
#include <string>

namespace inventory_tools {
[[= schemacpp::tool{"Only unit B declares this tool"}]] inline std::string only_b() {
  return "b";
}
} // namespace inventory_tools

namespace echo_tools {
[[= schemacpp::tool{"Echo a quantity"}]] std::int32_t echo(std::int32_t quantity);
} // namespace echo_tools

harnesscpp::Status register_inventory_from_b(harnesscpp::ToolRegistry& registry) {
  return registry.add<^^inventory_tools>();
}

harnesscpp::Status register_echo_from_b(harnesscpp::ToolRegistry& registry) {
  return registry.add<^^echo_tools::echo>();
}
