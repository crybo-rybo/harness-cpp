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
  GIT_TAG v0.6.0
)
FetchContent_MakeAvailable(mcp-in-cpp)

add_executable(mcp_tools mcp_tools.cpp mcp_integration_test.cpp)
target_link_libraries(mcp_tools PRIVATE harness-cpp::testing mcp::mcp harnesscpp_project_options)

add_library(harnesscpp_mcp_async STATIC async_mcp_tools.cpp)
target_include_directories(harnesscpp_mcp_async PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(harnesscpp_mcp_async PUBLIC harness-cpp::harness-cpp mcp::mcp PRIVATE harnesscpp_project_options)

add_executable(mcp_async_tools mcp_async_tools.cpp)
target_link_libraries(mcp_async_tools PRIVATE harnesscpp_mcp_async harness-cpp::testing harnesscpp_project_options)

add_executable(mcp_async_tests mcp_async_test.cpp)
target_link_libraries(mcp_async_tests PRIVATE harnesscpp_mcp_async harness-cpp::testing harnesscpp_project_options)

enable_testing()
add_test(NAME mcp.in_process COMMAND mcp_tools)
add_test(NAME mcp.stdio COMMAND mcp_tools --stdio)
add_test(NAME mcp.async.in_process COMMAND mcp_async_tools)
add_test(NAME mcp.async.stdio COMMAND mcp_async_tools --stdio)
add_test(NAME mcp.async.suite COMMAND mcp_async_tests)
set_tests_properties(
  mcp.in_process
  mcp.stdio
  mcp.async.in_process
  mcp.async.stdio
  mcp.async.suite
  PROPERTIES TIMEOUT 30
)
