#include <harnesscpp/tool_registry.hpp>

struct TravelArgs {
  int distance{};
};

void register_tool(harnesscpp::ToolRegistry& registry) {
  const auto status = registry.add_deferred<TravelArgs>(
      {
          .name = "travel",
          .description = "Must not compile when returning non-void",
      },
      [](TravelArgs, harnesscpp::ToolReply<int>) { return 1; });
  (void)status;
}
