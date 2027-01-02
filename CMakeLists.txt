# 3.30 is the first CMake that knows GCC's C++26 mode (cxx_std_26 below).
cmake_minimum_required(VERSION 3.30)

project(
  harness
  VERSION 0.17.0
  DESCRIPTION "Synchronous C++26 LLM agent library with reflected tool calling and streaming"
  LANGUAGES CXX
)

set(
  HARNESS_GENERATED_INCLUDE_DIR
  "${PROJECT_BINARY_DIR}/generated/include"
)
set(
  HARNESS_GENERATED_VERSION_HEADER
  "${HARNESS_GENERATED_INCLUDE_DIR}/harness/version.hpp"
)
configure_file(
  cmake/version.hpp.in
  "${HARNESS_GENERATED_VERSION_HEADER}"
  @ONLY
)

set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(CMakePackageConfigHelpers)
include(FetchContent)
include(GNUInstallDirs)

option(HARNESS_BUILD_TESTS "Build harness.cpp's tests" ${PROJECT_IS_TOP_LEVEL})
option(HARNESS_BUILD_EXAMPLES "Compile harness.cpp's examples" ${PROJECT_IS_TOP_LEVEL})
option(
  HARNESS_BUILD_TESTING_SUPPORT
  "Build and install harness::testing, the scripted-server package component"
  ${HARNESS_BUILD_TESTS}
)
option(HARNESS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ${PROJECT_IS_TOP_LEVEL})
set(
  HARNESS_SANITIZER
  "none"
  CACHE STRING
  "Sanitizer mode: none, address-undefined, or thread"
)
set_property(
  CACHE HARNESS_SANITIZER
  PROPERTY STRINGS none address-undefined thread
)

if(
  NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
  OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.2
)
  message(FATAL_ERROR "harness.cpp requires GCC 16.2 or newer (C++26 reflection)")
endif()

if(HARNESS_BUILD_TESTS)
  include(CTest)
endif()

include(cmake/SchemaCpp.cmake)

# scripts/lint.sh lints the C++23 reflection-free sources against the dependency
# headers that this build uses.
if(PROJECT_IS_TOP_LEVEL)
  file(
    GENERATE
    OUTPUT "${PROJECT_BINARY_DIR}/schemacpp-json-includes.txt"
    CONTENT "$<JOIN:$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:schema-cpp::json,INTERFACE_INCLUDE_DIRECTORIES>>,\n>\n"
  )
endif()

find_package(CURL 7.84 REQUIRED)
if(HARNESS_BUILD_TESTING_SUPPORT)
  find_package(Threads REQUIRED)
endif()

# Warning and sanitizer flags for harness.cpp's own targets; never exported.
add_library(harness_project_options INTERFACE)
target_compile_options(
  harness_project_options
  INTERFACE -Wall -Wextra -Wconversion -Wshadow
)
if(HARNESS_WARNINGS_AS_ERRORS)
  target_compile_options(harness_project_options INTERFACE -Werror)
endif()
if(HARNESS_SANITIZER STREQUAL "address-undefined")
  set(HARNESS_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
elseif(HARNESS_SANITIZER STREQUAL "thread")
  set(HARNESS_SANITIZER_FLAGS -fsanitize=thread)
elseif(NOT HARNESS_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unsupported HARNESS_SANITIZER: ${HARNESS_SANITIZER}")
endif()
if(HARNESS_SANITIZER_FLAGS)
  target_compile_options(
    harness_project_options
    INTERFACE ${HARNESS_SANITIZER_FLAGS} -fno-omit-frame-pointer
  )
  target_link_options(harness_project_options INTERFACE ${HARNESS_SANITIZER_FLAGS})
endif()

# Reflection-free C++23 layer: error helpers/redaction, blocking libcurl HTTP,
# JSON text helpers, and SSE framing. Compiled as C++23 without -freflection so
# clang-tidy can analyze it (scripts/lint.sh).
add_library(
  harness_c23
  OBJECT
    src/error.cpp
    src/http.cpp
    src/json_text.cpp
    src/sse.cpp
)
target_compile_features(harness_c23 PRIVATE cxx_std_23)
target_compile_options(harness_c23 PRIVATE -Werror=c++26-extensions)
set_target_properties(
  harness_c23
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  harness_c23
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harness_c23
  PUBLIC schema-cpp::json CURL::libcurl
  PRIVATE harness_project_options
)

# Sole production library: synchronous caller-thread Agent, reflected tools,
# and Anthropic / OpenAI-compatible wire providers.
add_library(
  harness
  STATIC
    src/agent.cpp
    src/describe.cpp
    src/providers/anthropic.cpp
    src/providers/openai.cpp
    src/tool.cpp
)
target_sources(harness PRIVATE $<TARGET_OBJECTS:harness_c23>)
add_library(harness::harness ALIAS harness)
set_target_properties(
  harness
  PROPERTIES
    EXPORT_NAME harness
    POSITION_INDEPENDENT_CODE ON
    CXX_EXTENSIONS OFF
)
target_compile_features(harness PUBLIC cxx_std_26)
target_compile_options(harness PUBLIC -freflection)
target_include_directories(
  harness
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${HARNESS_GENERATED_INCLUDE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harness
  PUBLIC schema-cpp::schema-cpp
  PRIVATE
    CURL::libcurl
    "$<BUILD_INTERFACE:harness_project_options>"
)

set(
  HARNESS_CORE_PUBLIC_HEADERS
  include/harness/agent.hpp
  include/harness/config.hpp
  include/harness/error.hpp
  include/harness/harness.hpp
  include/harness/message.hpp
  include/harness/tool.hpp
)
target_sources(
  harness
  PUBLIC
    FILE_SET harness_core_headers
    TYPE HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
    FILES ${HARNESS_CORE_PUBLIC_HEADERS}
    FILE_SET harness_generated_headers
    TYPE HEADERS
    BASE_DIRS "${HARNESS_GENERATED_INCLUDE_DIR}"
    FILES "${HARNESS_GENERATED_VERSION_HEADER}"
)

set(
  HARNESS_TESTING_PUBLIC_HEADERS
  "${PROJECT_SOURCE_DIR}/include/harness/testing/scripted_server.hpp"
  "${PROJECT_SOURCE_DIR}/include/harness/testing/streams.hpp"
)
if(HARNESS_BUILD_TESTING_SUPPORT)
  add_library(harness_testing STATIC testing/src/scripted_server.cpp)
  add_library(harness::testing ALIAS harness_testing)
  set_target_properties(
    harness_testing
    PROPERTIES
      EXPORT_NAME testing
      POSITION_INDEPENDENT_CODE ON
  )
  target_link_libraries(
    harness_testing
    PUBLIC harness::harness
    PRIVATE
      Threads::Threads
      "$<BUILD_INTERFACE:harness_project_options>"
  )
  target_sources(
    harness_testing
    PUBLIC
      FILE_SET harness_testing_headers
      TYPE HEADERS
      BASE_DIRS "${PROJECT_SOURCE_DIR}/include"
      FILES ${HARNESS_TESTING_PUBLIC_HEADERS}
  )

  install(
    TARGETS harness_testing
    EXPORT harnessTargets
    FILE_SET harness_testing_headers
      DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )
endif()

if(HARNESS_BUILD_EXAMPLES)
  block()
    if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
      set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/examples")
    endif()
    foreach(HARNESS_EXAMPLE IN ITEMS quickstart streaming)
      add_executable(harness_${HARNESS_EXAMPLE}_example examples/${HARNESS_EXAMPLE}.cpp)
      target_link_libraries(
        harness_${HARNESS_EXAMPLE}_example
        PRIVATE harness::harness harness_project_options
      )
    endforeach()
  endblock()
endif()

if(HARNESS_BUILD_TESTS)
  add_subdirectory(tests)
endif()

configure_package_config_file(
  cmake/harnessConfig.cmake.in
  "${PROJECT_BINARY_DIR}/harnessConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness"
)
write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/harnessConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMinorVersion
)

install(
  TARGETS harness
  EXPORT harnessTargets
  FILE_SET harness_core_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILE_SET harness_generated_headers
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
  EXPORT harnessTargets
  FILE harnessTargets.cmake
  NAMESPACE harness::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness"
)
install(
  FILES
    "${PROJECT_BINARY_DIR}/harnessConfig.cmake"
    "${PROJECT_BINARY_DIR}/harnessConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/harness"
)
install(
  FILES LICENSE
  DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)
