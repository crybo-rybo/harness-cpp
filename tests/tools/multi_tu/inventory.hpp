#pragma once

#include <harness/tool.hpp>

// Two translation units register tools under one name while seeing different
// declarations: each declares a different part of namespace inventory_tools, and
// declares echo_tools::echo with its own parameter name and description.
namespace inventory_tools {}

[[nodiscard]] harness::Status
register_inventory_from_a(harness::ToolRegistry& registry);
[[nodiscard]] harness::Status
register_inventory_from_b(harness::ToolRegistry& registry);
[[nodiscard]] harness::Status register_echo_from_a(harness::ToolRegistry& registry);
[[nodiscard]] harness::Status register_echo_from_b(harness::ToolRegistry& registry);
