#pragma once

#include <harnesscpp/tool_registry.hpp>

// Two translation units register tools under one name while seeing different
// declarations: each declares a different part of namespace inventory_tools, and
// declares echo_tools::echo with its own parameter name and description.
namespace inventory_tools {}

[[nodiscard]] harnesscpp::Status
register_inventory_from_a(harnesscpp::ToolRegistry& registry);
[[nodiscard]] harnesscpp::Status
register_inventory_from_b(harnesscpp::ToolRegistry& registry);
[[nodiscard]] harnesscpp::Status
register_echo_from_a(harnesscpp::ToolRegistry& registry);
[[nodiscard]] harnesscpp::Status
register_echo_from_b(harnesscpp::ToolRegistry& registry);
