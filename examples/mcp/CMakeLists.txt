# Opt-in example and offline integration test showing how to bind selected MCP
# tools into harnesscpp::ToolRegistry via mcp::bind_tools() (<mcp/bind_tools.hpp>).
#
# Kept separate from the top-level CMakeLists.txt so default harness-cpp builds
# and the installed harness-cpp package have no dependency on mcp-in-cpp.
#
# Build from the harness-cpp repository root (with a local mcp-in-cpp checkout
# while the immutable commit pin below is pending):
#
#   cmake -S examples/mcp -B build/mcp -G Ninja \
#     -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
#     -DFETCHCONTENT_SOURCE_DIR_MCP-IN-CPP=/path/to/mcp-in-cpp
#   cmake --build build/mcp --parallel 4
#   ctest --test-dir build/mcp --output-on-failure
cmake_minimum_required(VERSION 3.30)

project(
  harnesscpp_mcp_example
  DESCRIPTION "Opt-in MCP tool binding example and offline integration test for harness-cpp"
  LANGUAGES CXX
)

set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(
  NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
  OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.2
)
  message(FATAL_ERROR "harness-cpp and mcp-in-cpp require GCC 16.2 or newer (C++26 reflection)")
endif()

include(CTest)
include(FetchContent)

option(
  HARNESSCPP_MCP_USE_INSTALLED
  "Find an installed harness-cpp package instead of building the parent checkout"
  OFF
)
option(
  HARNESSCPP_MCP_WARNINGS_AS_ERRORS
  "Treat compiler warnings as errors in the MCP example and test"
  ON
)
set(
  HARNESSCPP_SANITIZER
  "none"
  CACHE STRING
  "Sanitizer mode forwarded to harness-cpp and mcp-in-cpp: none, address-undefined, or thread"
)
set_property(
  CACHE HARNESSCPP_SANITIZER
  PROPERTY STRINGS none address-undefined thread
)

# TODO(https://github.com/crybo-rybo/harness-cpp/issues/229): replace this
# pending placeholder with the immutable mcp-in-cpp commit SHA (or release tag)
# that lands crybo-rybo/mcp-in-cpp#52 (<mcp/bind_tools.hpp>) on schema-cpp 0.12.
set(
  HARNESSCPP_MCP_IN_CPP_GIT_TAG
  "PENDING_MCP_IN_CPP_52_COMMIT_SHA"
  CACHE STRING
  "Immutable git commit SHA or release tag of crybo-rybo/mcp-in-cpp providing <mcp/bind_tools.hpp>"
)

# 1. Acquire harness-cpp (and schema-cpp 0.12) first so mcp-in-cpp reuses the
#    exact same schema-cpp::schema-cpp target.
if(NOT TARGET harness-cpp::harness-cpp OR NOT TARGET harness-cpp::testing)
  if(NOT HARNESSCPP_MCP_USE_INSTALLED AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../CMakeLists.txt")
    block()
      set(HARNESSCPP_BUILD_TESTS OFF)
      set(HARNESSCPP_BUILD_EXAMPLES OFF)
      set(HARNESSCPP_BUILD_TESTING_SUPPORT ON)
      add_subdirectory(
        "${CMAKE_CURRENT_SOURCE_DIR}/../.."
        "${CMAKE_CURRENT_BINARY_DIR}/harness-cpp"
        EXCLUDE_FROM_ALL
      )
    endblock()
  else()
    find_package(harness-cpp 0.15 CONFIG REQUIRED COMPONENTS testing)
  endif()
endif()

# 2. Acquire mcp-in-cpp (schema-cpp 0.12 + <mcp/bind_tools.hpp>).
#    Skip find_package when the caller explicitly overrides the source tree via
#    FETCHCONTENT_SOURCE_DIR_MCP-IN-CPP.
if(NOT TARGET mcp::mcp AND NOT FETCHCONTENT_SOURCE_DIR_MCP-IN-CPP)
  find_package(mcp-in-cpp 0.5 CONFIG QUIET)
endif()

if(NOT TARGET mcp::mcp)
  if(
    NOT FETCHCONTENT_SOURCE_DIR_MCP-IN-CPP
    AND HARNESSCPP_MCP_IN_CPP_GIT_TAG MATCHES "^PENDING_"
  )
    message(
      FATAL_ERROR
      "The immutable mcp-in-cpp dependency pin (HARNESSCPP_MCP_IN_CPP_GIT_TAG) is "
      "still pending crybo-rybo/mcp-in-cpp#52. Pass "
      "-DFETCHCONTENT_SOURCE_DIR_MCP-IN-CPP=/path/to/mcp-in-cpp, pass "
      "-DHARNESSCPP_MCP_IN_CPP_GIT_TAG=<commit-sha>, or install mcp-in-cpp >= 0.5 "
      "and set CMAKE_PREFIX_PATH."
    )
  endif()

  block()
    set(MCP_BUILD_TESTS OFF)
    set(MCP_BUILD_EXAMPLES OFF)
    set(MCP_INSTALL OFF)
    set(MCP_WARNINGS_AS_ERRORS OFF)
    set(MCP_SANITIZER "${HARNESSCPP_SANITIZER}")
    FetchContent_Declare(
      mcp-in-cpp
      GIT_REPOSITORY https://github.com/crybo-rybo/mcp-in-cpp.git
      GIT_TAG "${HARNESSCPP_MCP_IN_CPP_GIT_TAG}"
      SYSTEM
    )
    FetchContent_MakeAvailable(mcp-in-cpp)
  endblock()
endif()

add_library(harnesscpp_mcp_options INTERFACE)
target_compile_options(
  harnesscpp_mcp_options
  INTERFACE -Wall -Wextra -Wconversion -Wshadow
)
if(HARNESSCPP_MCP_WARNINGS_AS_ERRORS)
  target_compile_options(harnesscpp_mcp_options INTERFACE -Werror)
endif()
if(HARNESSCPP_SANITIZER STREQUAL "address-undefined")
  set(HARNESSCPP_MCP_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
elseif(HARNESSCPP_SANITIZER STREQUAL "thread")
  set(HARNESSCPP_MCP_SANITIZER_FLAGS -fsanitize=thread)
elseif(NOT HARNESSCPP_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unsupported HARNESSCPP_SANITIZER: ${HARNESSCPP_SANITIZER}")
endif()
if(HARNESSCPP_MCP_SANITIZER_FLAGS)
  target_compile_options(
    harnesscpp_mcp_options
    INTERFACE ${HARNESSCPP_MCP_SANITIZER_FLAGS} -fno-omit-frame-pointer
  )
  target_link_options(harnesscpp_mcp_options INTERFACE ${HARNESSCPP_MCP_SANITIZER_FLAGS})
endif()

add_executable(harnesscpp_mcp_example mcp_tools.cpp)
target_link_libraries(
  harnesscpp_mcp_example
  PRIVATE
    harness-cpp::testing
    mcp::mcp
    harnesscpp_mcp_options
)

add_executable(harnesscpp_mcp_integration_test mcp_integration_test.cpp)
target_link_libraries(
  harnesscpp_mcp_integration_test
  PRIVATE
    harness-cpp::testing
    mcp::mcp
    harnesscpp_mcp_options
)

if(BUILD_TESTING)
  add_test(
    NAME mcp.example.schemas
    COMMAND harnesscpp_mcp_example --schemas
  )
  add_test(
    NAME mcp.example.offline
    COMMAND harnesscpp_mcp_example
  )
  add_test(
    NAME mcp.example.stdio
    COMMAND harnesscpp_mcp_example --stdio
  )
  add_test(
    NAME mcp.integration
    COMMAND harnesscpp_mcp_integration_test
  )
  set_tests_properties(
    mcp.example.schemas mcp.example.offline mcp.example.stdio mcp.integration
    PROPERTIES TIMEOUT 30
  )
endif()
