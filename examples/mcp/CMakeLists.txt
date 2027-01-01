# Standalone so neither the default build nor the installed package needs MCP.
cmake_minimum_required(VERSION 3.30)
project(harnesscpp_mcp_example LANGUAGES CXX)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Both projects use the same schema-cpp targets.
add_subdirectory(../.. harness-cpp EXCLUDE_FROM_ALL)
include(FetchContent)
set(MCP_INSTALL OFF)
set(MCP_SANITIZER "${HARNESSCPP_SANITIZER}")
FetchContent_Declare(
  mcp-in-cpp
  GIT_REPOSITORY https://github.com/crybo-rybo/mcp-in-cpp.git
  GIT_TAG 886321d8dd9e842b5fcd1068b3739cd74cace719
)
FetchContent_MakeAvailable(mcp-in-cpp)

add_executable(mcp_tools mcp_tools.cpp mcp_integration_test.cpp)
target_link_libraries(mcp_tools PRIVATE harness-cpp::testing mcp::mcp harnesscpp_project_options)

enable_testing()
add_test(NAME mcp.in_process COMMAND mcp_tools)
add_test(NAME mcp.stdio COMMAND mcp_tools --stdio)
set_tests_properties(mcp.in_process mcp.stdio PROPERTIES TIMEOUT 30)
