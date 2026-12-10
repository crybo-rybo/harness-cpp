# 3.30 is the first CMake that knows GCC's C++26 mode (cxx_std_26 below).
cmake_minimum_required(VERSION 3.30)

project(
  scry
  VERSION 0.11.0
  DESCRIPTION "A main-loop-friendly C++ LLM harness"
  LANGUAGES CXX
)

# The CMake project version above is the only place the release number lives;
# the public <scry/version.hpp> is generated from it so the two cannot drift.
#
# To cut a release: raise the version above; update the find_package version and
# the FetchContent GIT_TAG in README.md and the version assertions in
# tests/public_api_contract.cpp; then
#   git tag vX.Y.Z && git push origin vX.Y.Z
#   gh release create vX.Y.Z --generate-notes
# The release notes live on the GitHub release. No workflow publishes one.
set(
  SCRY_GENERATED_INCLUDE_DIR
  "${PROJECT_BINARY_DIR}/generated/include"
)
set(
  SCRY_GENERATED_VERSION_HEADER
  "${SCRY_GENERATED_INCLUDE_DIR}/scry/version.hpp"
)
configure_file(
  cmake/version.hpp.in
  "${SCRY_GENERATED_VERSION_HEADER}"
  @ONLY
)

# Scry uses no C++ modules. From CMake 3.28 the default is to scan every
# C++20-and-later source for module dependencies, which adds -fmodules-ts to
# each GCC compile; GCC's module mode then fails on libstdc++ headers against
# the macOS SDK. Scanning is off everywhere this project compiles C++.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(CMakePackageConfigHelpers)
include(FetchContent)
include(GNUInstallDirs)

option(SCRY_BUILD_TESTS "Build Scry's tests" ${PROJECT_IS_TOP_LEVEL})
option(SCRY_BUILD_EXAMPLES "Compile Scry's examples" ${PROJECT_IS_TOP_LEVEL})
option(
  SCRY_BUILD_TESTING_SUPPORT
  "Build and install scry::testing, the scripted-server package component"
  ON
)
option(SCRY_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ${PROJECT_IS_TOP_LEVEL})
set(
  SCRY_SANITIZER
  "none"
  CACHE STRING
  "Sanitizer mode: none, address-undefined, or thread"
)
set_property(
  CACHE SCRY_SANITIZER
  PROPERTY STRINGS none address-undefined thread
)

# The public API uses C++26 reflection (P2996), which only GCC 16+ compiles.
# Scrydantic requires GCC 16.2: 16.1 has reflection bugs that 16.2 fixes, and
# 16.0.x versions are development snapshots.
if(
  NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
  OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.2
)
  message(FATAL_ERROR "Scry requires GCC 16.2 or newer (C++26 reflection)")
endif()

# CTest is enabled before any subdirectory registers tests.
if(SCRY_BUILD_TESTS)
  include(CTest)
endif()

include(cmake/Scrydantic.cmake)

# scripts/lint.sh lints the kernel against the dependency headers that this build
# uses, whether Scrydantic was fetched, installed, or supplied by a parent project.
if(PROJECT_IS_TOP_LEVEL)
  file(
    GENERATE
    OUTPUT "${PROJECT_BINARY_DIR}/scrydantic-json-includes.txt"
    CONTENT "$<JOIN:$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:scrydantic::json,INTERFACE_INCLUDE_DIRECTORIES>>,\n>\n"
  )
endif()

find_package(CURL 7.84 REQUIRED)
find_package(Threads REQUIRED)

# Warning and sanitizer flags for Scry's own targets; never exported.
add_library(scry_project_options INTERFACE)
target_compile_options(
  scry_project_options
  INTERFACE -Wall -Wextra -Wconversion -Wshadow
)
if(SCRY_WARNINGS_AS_ERRORS)
  target_compile_options(scry_project_options INTERFACE -Werror)
endif()
if(SCRY_SANITIZER STREQUAL "address-undefined")
  set(SCRY_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
elseif(SCRY_SANITIZER STREQUAL "thread")
  set(SCRY_SANITIZER_FLAGS -fsanitize=thread)
elseif(NOT SCRY_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unsupported SCRY_SANITIZER: ${SCRY_SANITIZER}")
endif()
if(SCRY_SANITIZER_FLAGS)
  target_compile_options(
    scry_project_options
    INTERFACE ${SCRY_SANITIZER_FLAGS} -fno-omit-frame-pointer
  )
  target_link_options(scry_project_options INTERFACE ${SCRY_SANITIZER_FLAGS})
endif()

# The kernel is the reflection-free layer under the library: Scry's JSON text
# helpers over Scrydantic's JSON core, the SSE parser, retry delay arithmetic,
# and the transport seam with its libcurl implementation, which is everything
# that parses untrusted bytes apart from Scrydantic's JSON core. It is compiled as
# C++23 without -freflection, so plain clang-tidy can analyze it
# (scripts/lint.sh). It never links scry or scrydantic::scrydantic, so their
# PUBLIC C++26 and -freflection cannot reach it; it links only Scrydantic's C++23
# JSON core. src/kernel/kernel.hpp states the include boundary.
add_library(
  scry_kernel
  OBJECT
    src/kernel/error.cpp
    src/kernel/json_text.cpp
    src/kernel/retry.cpp
    src/kernel/sse.cpp
    src/kernel/transport/curl_transport.cpp
)
target_compile_features(scry_kernel PRIVATE cxx_std_23)
# In C++23 mode GCC rejects a reflection operator outright but accepts a P3394
# annotation with only a -Wc++26-extensions warning, so that warning is an error
# for the kernel even when SCRY_WARNINGS_AS_ERRORS is off.
target_compile_options(scry_kernel PRIVATE -Werror=c++26-extensions)
set_target_properties(
  scry_kernel
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  scry_kernel
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
# A target that links the kernel objects directly, such as a kernel test, also
# needs the JSON core, libcurl, and Threads at link time. scry takes the objects
# through $<TARGET_OBJECTS:...> instead and declares those dependencies itself.
target_link_libraries(
  scry_kernel
  PUBLIC scrydantic::json CURL::libcurl Threads::Threads
  PRIVATE scry_project_options
)

add_library(
  scry
  STATIC
    src/machine/turn_machine.cpp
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
# The kernel's objects are archived into scry as sources rather than linked as a
# target, so scry_kernel never becomes a dependency of the installed export set.
target_sources(scry PRIVATE $<TARGET_OBJECTS:scry_kernel>)
add_library(scry::scry ALIAS scry)
set_target_properties(
  scry
  PROPERTIES
    EXPORT_NAME scry
    POSITION_INDEPENDENT_CODE ON
    CXX_EXTENSIONS OFF
)
target_compile_features(scry PUBLIC cxx_std_26)
target_compile_options(scry PUBLIC -freflection)
target_include_directories(
  scry
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${SCRY_GENERATED_INCLUDE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  scry
  PUBLIC scrydantic::scrydantic
  PRIVATE
    CURL::libcurl
    Threads::Threads
    "$<BUILD_INTERFACE:scry_project_options>"
)

set(
  SCRY_CORE_PUBLIC_HEADERS
  include/scry/config.hpp
  include/scry/conversation.hpp
  include/scry/error.hpp
  include/scry/events.hpp
  include/scry/harness.hpp
  include/scry/message.hpp
  include/scry/response_format.hpp
  include/scry/scry.hpp
  include/scry/tool.hpp
  include/scry/tool_registry.hpp
  include/scry/turn.hpp
  include/scry/turn_id.hpp
  include/scry/unique_function.hpp
)
target_sources(
  scry
  PUBLIC
    FILE_SET scry_core_headers
    TYPE HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES ${SCRY_CORE_PUBLIC_HEADERS}
    FILE_SET scry_generated_headers
    TYPE HEADERS
    BASE_DIRS "${SCRY_GENERATED_INCLUDE_DIR}"
    FILES "${SCRY_GENERATED_VERSION_HEADER}"
)

set(
  SCRY_TESTING_PUBLIC_HEADERS
  "${PROJECT_SOURCE_DIR}/include/scry/testing/scripted_server.hpp"
  "${PROJECT_SOURCE_DIR}/include/scry/testing/streams.hpp"
)
if(SCRY_BUILD_TESTING_SUPPORT)
  # scry::testing is a scripted HTTP server on loopback. A test drives the public
  # Harness against it, so the library uses only the public headers of scry::scry.
  add_library(scry_testing STATIC testing/src/scripted_server.cpp)
  add_library(scry::testing ALIAS scry_testing)
  set_target_properties(
    scry_testing
    PROPERTIES
      EXPORT_NAME testing
      POSITION_INDEPENDENT_CODE ON
  )
  target_link_libraries(
    scry_testing
    PUBLIC scry::scry
    PRIVATE
      Threads::Threads
      "$<BUILD_INTERFACE:scry_project_options>"
  )
  target_sources(
    scry_testing
    PUBLIC
      FILE_SET scry_testing_headers
      TYPE HEADERS
      BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
      FILES ${SCRY_TESTING_PUBLIC_HEADERS}
  )

  # The component ships in the same export set as scry::scry: the config file
  # reports it as found when the installed targets file defines it, which is the
  # only way an install configured with SCRY_BUILD_TESTING_SUPPORT=OFF can be told
  # apart from one that carries it.
  install(
    TARGETS scry_testing
    EXPORT scryTargets
    FILE_SET scry_testing_headers
      DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
endif()

if(SCRY_BUILD_EXAMPLES)
  block()
    if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
      set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/examples")
    endif()
    foreach(SCRY_EXAMPLE IN ITEMS quickstart main_loop tools typed_answer)
      add_executable(scry_${SCRY_EXAMPLE}_example examples/${SCRY_EXAMPLE}.cpp)
      target_link_libraries(
        scry_${SCRY_EXAMPLE}_example
        PRIVATE scry::scry scry_project_options
      )
    endforeach()

    # Needs no model, so tests/CMakeLists.txt runs it under ctest.
    if(SCRY_BUILD_TESTING_SUPPORT)
      add_executable(scry_scripted_testing_example examples/testing_scripted.cpp)
      target_link_libraries(
        scry_scripted_testing_example
        PRIVATE scry::testing scry_project_options
      )
    endif()
  endblock()
endif()

if(SCRY_BUILD_TESTS)
  add_subdirectory(tests)
endif()

configure_package_config_file(
  cmake/scryConfig.cmake.in
  "${PROJECT_BINARY_DIR}/scryConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/scry"
)
# Pre-1.0, minor releases may break API; SameMinorVersion keeps a consumer's
# find_package(scry 0.1) from silently accepting an incompatible 0.2 install.
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/scryConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMinorVersion
)

install(
  TARGETS scry
  EXPORT scryTargets
  FILE_SET scry_core_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILE_SET scry_generated_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
  EXPORT scryTargets
  FILE scryTargets.cmake
  NAMESPACE scry::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/scry"
)
install(
  FILES
    "${PROJECT_BINARY_DIR}/scryConfig.cmake"
    "${PROJECT_BINARY_DIR}/scryConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/scry"
)
install(
  FILES LICENSE
  DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)
