#include <harnesscpp/tool_registry.hpp>

struct UnsupportedArguments {
  char value{};
};

void register_tool(harnesscpp::ToolRegistry& registry) {
  const auto status = registry.add<UnsupportedArguments>(
      {
          .name = "unsupported_arguments",
          .description = "Must not compile",
      },
      [](UnsupportedArguments) { return 0; });
  (void)status;
}
