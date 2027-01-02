# 3.30 is the first CMake that knows GCC's C++26 mode (cxx_std_26 below).
cmake_minimum_required(VERSION 3.30)

project(
  harness-cpp
  VERSION 0.15.0
  DESCRIPTION "C++26 LLM and agent runtime with tool calling, structured outputs and streaming"
  LANGUAGES CXX
)

# The CMake project version above is the only place the release number lives;
# the public <harnesscpp/version.hpp> is generated from it so the two cannot drift.
#
# To cut a release, check the project version, the find_package version in
# docs/cookbook.md, the FetchContent GIT_TAG in README.md and the version
# assertions in tests/public_api_contract.cpp. Then run
#   git tag vX.Y.Z && git push origin vX.Y.Z
#   gh release create vX.Y.Z --generate-notes
# The release notes live on the GitHub release. No workflow publishes one.
set(
  HARNESSCPP_GENERATED_INCLUDE_DIR
  "${PROJECT_BINARY_DIR}/generated/include"
)
set(
  HARNESSCPP_GENERATED_VERSION_HEADER
  "${HARNESSCPP_GENERATED_INCLUDE_DIR}/harnesscpp/version.hpp"
)
configure_file(
  cmake/version.hpp.in
  "${HARNESSCPP_GENERATED_VERSION_HEADER}"
  @ONLY
)

# harness-cpp uses no C++ modules. From CMake 3.28 the default is to scan every
# C++20-and-later source for module dependencies, which adds -fmodules-ts to
# each GCC compile; GCC's module mode then fails on libstdc++ headers against
# the macOS SDK. Scanning is off everywhere this project compiles C++.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(CMakePackageConfigHelpers)
include(FetchContent)
include(GNUInstallDirs)

option(HARNESSCPP_BUILD_TESTS "Build harness-cpp's tests" ${PROJECT_IS_TOP_LEVEL})
option(HARNESSCPP_BUILD_EXAMPLES "Compile harness-cpp's examples" ${PROJECT_IS_TOP_LEVEL})
option(
  HARNESSCPP_BUILD_TESTING_SUPPORT
  "Build and install harness-cpp::testing, the scripted-server package component"
  ON
)
option(HARNESSCPP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ${PROJECT_IS_TOP_LEVEL})
set(
  HARNESSCPP_SANITIZER
  "none"
  CACHE STRING
  "Sanitizer mode: none, address-undefined, or thread"
)
set_property(
  CACHE HARNESSCPP_SANITIZER
  PROPERTY STRINGS none address-undefined thread
)

# The public API uses C++26 reflection (P2996), which only GCC 16+ compiles.
# schemacpp requires GCC 16.2: 16.1 has reflection bugs that 16.2 fixes, and
# 16.0.x versions are development snapshots.
if(
  NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
  OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.2
)
  message(FATAL_ERROR "harness-cpp requires GCC 16.2 or newer (C++26 reflection)")
endif()

# CTest is enabled before any subdirectory registers tests.
if(HARNESSCPP_BUILD_TESTS)
  include(CTest)
endif()

include(cmake/SchemaCpp.cmake)

# scripts/lint.sh lints the kernel against the dependency headers that this build
# uses, whether schemacpp was fetched, installed, or supplied by a parent project.
if(PROJECT_IS_TOP_LEVEL)
  file(
    GENERATE
    OUTPUT "${PROJECT_BINARY_DIR}/schemacpp-json-includes.txt"
    CONTENT "$<JOIN:$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:schema-cpp::json,INTERFACE_INCLUDE_DIRECTORIES>>,\n>\n"
  )
endif()

find_package(CURL 7.84 REQUIRED)
find_package(Threads REQUIRED)

# Warning and sanitizer flags for harness-cpp's own targets; never exported.
add_library(harnesscpp_project_options INTERFACE)
target_compile_options(
  harnesscpp_project_options
  INTERFACE -Wall -Wextra -Wconversion -Wshadow
)
if(HARNESSCPP_WARNINGS_AS_ERRORS)
  target_compile_options(harnesscpp_project_options INTERFACE -Werror)
endif()
if(HARNESSCPP_SANITIZER STREQUAL "address-undefined")
  set(HARNESSCPP_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
elseif(HARNESSCPP_SANITIZER STREQUAL "thread")
  set(HARNESSCPP_SANITIZER_FLAGS -fsanitize=thread)
elseif(NOT HARNESSCPP_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unsupported HARNESSCPP_SANITIZER: ${HARNESSCPP_SANITIZER}")
endif()
if(HARNESSCPP_SANITIZER_FLAGS)
  target_compile_options(
    harnesscpp_project_options
    INTERFACE ${HARNESSCPP_SANITIZER_FLAGS} -fno-omit-frame-pointer
  )
  target_link_options(harnesscpp_project_options INTERFACE ${HARNESSCPP_SANITIZER_FLAGS})
endif()

# The reflection-free C++23 core shared by both the synchronous agent and the
# legacy runtime during the Milestone A transition: error factory, JSON text
# helpers, SSE parser, and transport policy. Compiled as C++23 without
# -freflection so clang-tidy can analyze it.
add_library(
  harnesscpp_core_kernel
  OBJECT
    src/kernel/error.cpp
    src/kernel/json_text.cpp
    src/kernel/sse.cpp
    src/kernel/transport/transport_policy.cpp
)
target_compile_features(harnesscpp_core_kernel PRIVATE cxx_std_23)
target_compile_options(harnesscpp_core_kernel PRIVATE -Werror=c++26-extensions)
set_target_properties(
  harnesscpp_core_kernel
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  harnesscpp_core_kernel
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harnesscpp_core_kernel
  PUBLIC schema-cpp::json
  PRIVATE harnesscpp_project_options
)

# Direct blocking libcurl HTTP POST for the synchronous Agent, compiled as C++23
# without reflection and without curl_multi or custom DNS threads.
add_library(harnesscpp_http OBJECT src/http.cpp)
target_compile_features(harnesscpp_http PRIVATE cxx_std_23)
target_compile_options(harnesscpp_http PRIVATE -Werror=c++26-extensions)
set_target_properties(
  harnesscpp_http
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  harnesscpp_http
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harnesscpp_http
  PUBLIC schema-cpp::json CURL::libcurl
  PRIVATE harnesscpp_project_options
)

# Synchronous caller-thread Agent target (Milestone A / plan step 2). Links NO
# worker, turn machine, pump, queue, retry scheduler, curl_multi, or DNS threads.
# Becomes the sole harness-cpp::harness-cpp library target in plan step 4 once
# the legacy runtime is removed.
add_library(
  harnesscpp_agent
  STATIC
    src/agent.cpp
    src/core/describe.cpp
    src/provider/answer_schema.cpp
    src/provider/anthropic.cpp
    src/provider/openai.cpp
    src/runtime/tool_dispatch.cpp
    src/runtime/tool_registry.cpp
)
target_sources(
  harnesscpp_agent
  PRIVATE
    $<TARGET_OBJECTS:harnesscpp_core_kernel>
    $<TARGET_OBJECTS:harnesscpp_http>
)
add_library(harness-cpp::agent ALIAS harnesscpp_agent)
add_library(harnesscpp::agent ALIAS harnesscpp_agent)
set_target_properties(
  harnesscpp_agent
  PROPERTIES
    EXPORT_NAME agent
    POSITION_INDEPENDENT_CODE ON
    CXX_EXTENSIONS OFF
)
target_compile_features(harnesscpp_agent PUBLIC cxx_std_26)
target_compile_options(harnesscpp_agent PUBLIC -freflection)
target_include_directories(
  harnesscpp_agent
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${HARNESSCPP_GENERATED_INCLUDE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harnesscpp_agent
  PUBLIC schema-cpp::schema-cpp
  PRIVATE
    CURL::libcurl
    "$<BUILD_INTERFACE:harnesscpp_project_options>"
)

# Legacy kernel pieces (retry math and multi/DNS CurlTransport), kept until
# plan step 4 removes the asynchronous runtime.
add_library(
  harnesscpp_kernel
  OBJECT
    src/kernel/retry.cpp
    src/kernel/transport/curl_transport.cpp
)
target_compile_features(harnesscpp_kernel PRIVATE cxx_std_23)
# In C++23 mode GCC rejects a reflection operator outright but accepts a P3394
# annotation with only a -Wc++26-extensions warning, so that warning is an error
# for the kernel even when HARNESSCPP_WARNINGS_AS_ERRORS is off.
target_compile_options(harnesscpp_kernel PRIVATE -Werror=c++26-extensions)
set_target_properties(
  harnesscpp_kernel
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  harnesscpp_kernel
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
# A target that links the kernel objects directly, such as a kernel test, also
# needs the shared core kernel, JSON core, libcurl, and Threads at link time.
target_link_libraries(
  harnesscpp_kernel
  PUBLIC harnesscpp_core_kernel schema-cpp::json CURL::libcurl Threads::Threads
  PRIVATE harnesscpp_project_options
)

add_library(
  harnesscpp
  STATIC
    src/core/describe.cpp
    src/machine/turn_machine.cpp
    src/provider/answer_schema.cpp
    src/provider/anthropic.cpp
    src/provider/openai.cpp
    src/runtime/config.cpp
    src/runtime/conversation.cpp
    src/runtime/conversation_persistence.cpp
    src/runtime/harness.cpp
    src/runtime/pump.cpp
    src/runtime/queue.cpp
    src/runtime/tool_dispatch.cpp
    src/runtime/tool_registry.cpp
    src/runtime/turn.cpp
    src/runtime/turn_route.cpp
    src/runtime/worker.cpp
)
# The kernel's objects are archived into harnesscpp as sources rather than linked as a
# target, so harnesscpp_kernel never becomes a dependency of the installed export set.
target_sources(
  harnesscpp
  PRIVATE
    $<TARGET_OBJECTS:harnesscpp_core_kernel>
    $<TARGET_OBJECTS:harnesscpp_kernel>
)
add_library(harness-cpp::harness-cpp ALIAS harnesscpp)
add_library(harnesscpp::harnesscpp ALIAS harnesscpp)
set_target_properties(
  harnesscpp
  PROPERTIES
    EXPORT_NAME harness-cpp
    POSITION_INDEPENDENT_CODE ON
    CXX_EXTENSIONS OFF
)
target_compile_features(harnesscpp PUBLIC cxx_std_26)
target_compile_options(harnesscpp PUBLIC -freflection)
target_include_directories(
  harnesscpp
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${HARNESSCPP_GENERATED_INCLUDE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harnesscpp
  PUBLIC schema-cpp::schema-cpp
  PRIVATE
    CURL::libcurl
    Threads::Threads
    "$<BUILD_INTERFACE:harnesscpp_project_options>"
)

set(
  HARNESSCPP_CORE_PUBLIC_HEADERS
  include/harnesscpp/agent.hpp
  include/harnesscpp/config.hpp
  include/harnesscpp/conversation.hpp
  include/harnesscpp/error.hpp
  include/harnesscpp/events.hpp
  include/harnesscpp/harness.hpp
  include/harnesscpp/message.hpp
  include/harnesscpp/response_format.hpp
  include/harnesscpp/harnesscpp.hpp
  include/harnesscpp/tool.hpp
  include/harnesscpp/tool_registry.hpp
  include/harnesscpp/turn.hpp
  include/harnesscpp/turn_id.hpp
)
target_sources(
  harnesscpp
  PUBLIC
    FILE_SET harnesscpp_core_headers
    TYPE HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES ${HARNESSCPP_CORE_PUBLIC_HEADERS}
    FILE_SET harnesscpp_generated_headers
    TYPE HEADERS
    BASE_DIRS "${HARNESSCPP_GENERATED_INCLUDE_DIR}"
    FILES "${HARNESSCPP_GENERATED_VERSION_HEADER}"
)

set(
  HARNESSCPP_TESTING_PUBLIC_HEADERS
  "${PROJECT_SOURCE_DIR}/include/harnesscpp/testing/scripted_server.hpp"
  "${PROJECT_SOURCE_DIR}/include/harnesscpp/testing/streams.hpp"
)
if(HARNESSCPP_BUILD_TESTING_SUPPORT)
  # Standalone scripted HTTP server object, independent of the legacy runtime so
  # synchronous Agent tests can use it without transitively linking harnesscpp.
  add_library(harnesscpp_scripted_server OBJECT testing/src/scripted_server.cpp)
  target_compile_features(harnesscpp_scripted_server PRIVATE cxx_std_23)
  set_target_properties(
    harnesscpp_scripted_server
    PROPERTIES
      CXX_STANDARD 23
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
      POSITION_INDEPENDENT_CODE ON
  )
  target_include_directories(
    harnesscpp_scripted_server
    PRIVATE "${PROJECT_SOURCE_DIR}/include"
  )
  target_link_libraries(
    harnesscpp_scripted_server
    PUBLIC schema-cpp::json Threads::Threads
    PRIVATE harnesscpp_project_options
  )

  # harness-cpp::testing is a scripted HTTP server on loopback. A test drives the public
  # Harness against it, so the library uses only the public headers of harness-cpp::harness-cpp.
  add_library(harnesscpp_testing STATIC $<TARGET_OBJECTS:harnesscpp_scripted_server>)
  add_library(harness-cpp::testing ALIAS harnesscpp_testing)
  add_library(harnesscpp::testing ALIAS harnesscpp_testing)
  set_target_properties(
    harnesscpp_testing
    PROPERTIES
      EXPORT_NAME testing
      POSITION_INDEPENDENT_CODE ON
  )
  target_link_libraries(
    harnesscpp_testing
    PUBLIC harness-cpp::harness-cpp
    PRIVATE
      Threads::Threads
      "$<BUILD_INTERFACE:harnesscpp_project_options>"
  )
  target_sources(
    harnesscpp_testing
    PUBLIC
      FILE_SET harnesscpp_testing_headers
      TYPE HEADERS
      BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
      FILES ${HARNESSCPP_TESTING_PUBLIC_HEADERS}
  )

  # The component ships in the same export set as harness-cpp::harness-cpp: the config file
  # reports it as found when the installed targets file defines it, which is the
  # only way an install configured with HARNESSCPP_BUILD_TESTING_SUPPORT=OFF can be told
  # apart from one that carries it.
  install(
    TARGETS harnesscpp_testing
    EXPORT harness-cppTargets
    FILE_SET harnesscpp_testing_headers
      DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
endif()

if(HARNESSCPP_BUILD_EXAMPLES)
  block()
    if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
      set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/examples")
    endif()
    foreach(HARNESSCPP_AGENT_EXAMPLE IN ITEMS agent_quickstart agent_streaming)
      add_executable(
        harnesscpp_${HARNESSCPP_AGENT_EXAMPLE}_example
        examples/${HARNESSCPP_AGENT_EXAMPLE}.cpp
      )
      target_link_libraries(
        harnesscpp_${HARNESSCPP_AGENT_EXAMPLE}_example
        PRIVATE harness-cpp::agent harnesscpp_project_options
      )
    endforeach()

    foreach(HARNESSCPP_EXAMPLE IN ITEMS quickstart main_loop tools typed_answer)
      add_executable(harnesscpp_${HARNESSCPP_EXAMPLE}_example examples/${HARNESSCPP_EXAMPLE}.cpp)
      target_link_libraries(
        harnesscpp_${HARNESSCPP_EXAMPLE}_example
        PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
      )
    endforeach()

    # These need no model, so tests/CMakeLists.txt runs them under ctest.
    if(HARNESSCPP_BUILD_TESTING_SUPPORT)
      add_executable(harnesscpp_scripted_testing_example examples/testing_scripted.cpp)
      add_executable(harnesscpp_typed_payloads_example examples/typed_payloads.cpp)
      foreach(HARNESSCPP_EXAMPLE IN ITEMS scripted_testing typed_payloads)
        target_link_libraries(
          harnesscpp_${HARNESSCPP_EXAMPLE}_example
          PRIVATE harness-cpp::testing harnesscpp_project_options
        )
      endforeach()
    endif()
  endblock()
endif()

if(HARNESSCPP_BUILD_TESTS)
  add_subdirectory(tests)
endif()

configure_package_config_file(
  cmake/harness-cppConfig.cmake.in
  "${PROJECT_BINARY_DIR}/harness-cppConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness-cpp"
)
# Pre-1.0, minor releases may break API; SameMinorVersion keeps a consumer's
# find_package(harness-cpp 0.1) from silently accepting an incompatible 0.2 install.
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/harness-cppConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMinorVersion
)

install(
  TARGETS harnesscpp
  EXPORT harness-cppTargets
  FILE_SET harnesscpp_core_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILE_SET harnesscpp_generated_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
  TARGETS harnesscpp_agent
  EXPORT harness-cppTargets
)
install(
  EXPORT harness-cppTargets
  FILE harness-cppTargets.cmake
  NAMESPACE harness-cpp::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness-cpp"
)
install(
  FILES
    "${PROJECT_BINARY_DIR}/harness-cppConfig.cmake"
    "${PROJECT_BINARY_DIR}/harness-cppConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness-cpp"
)
# Keep find_package(harnesscpp) working for pre-rename consumers.
foreach(suffix IN ITEMS Config ConfigVersion)
  install(
    FILES "${PROJECT_BINARY_DIR}/harness-cpp${suffix}.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harnesscpp"
    RENAME "harnesscpp${suffix}.cmake"
  )
endforeach()
install(
  FILES LICENSE
  DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)
