# 3.30 is the first CMake that knows GCC's C++26 mode (cxx_std_26 below).
cmake_minimum_required(VERSION 3.30)

project(
  harness-cpp
  VERSION 0.16.0
  DESCRIPTION "Synchronous C++26 LLM agent library with reflected tool calling and streaming"
  LANGUAGES CXX
)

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

set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(CMakePackageConfigHelpers)
include(FetchContent)
include(GNUInstallDirs)

option(HARNESSCPP_BUILD_TESTS "Build harness-cpp's tests" ${PROJECT_IS_TOP_LEVEL})
option(HARNESSCPP_BUILD_EXAMPLES "Compile harness-cpp's examples" ${PROJECT_IS_TOP_LEVEL})
option(
  HARNESSCPP_BUILD_TESTING_SUPPORT
  "Build and install harness-cpp::testing, the scripted-server package component"
  ${HARNESSCPP_BUILD_TESTS}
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

if(
  NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
  OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.2
)
  message(FATAL_ERROR "harness-cpp requires GCC 16.2 or newer (C++26 reflection)")
endif()

if(HARNESSCPP_BUILD_TESTS)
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
if(HARNESSCPP_BUILD_TESTING_SUPPORT)
  find_package(Threads REQUIRED)
endif()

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

# Reflection-free C++23 layer: error helpers/redaction, blocking libcurl HTTP,
# JSON text helpers, and SSE framing. Compiled as C++23 without -freflection so
# clang-tidy can analyze it (scripts/lint.sh).
add_library(
  harnesscpp_c23
  OBJECT
    src/error.cpp
    src/http.cpp
    src/json_text.cpp
    src/sse.cpp
)
target_compile_features(harnesscpp_c23 PRIVATE cxx_std_23)
target_compile_options(harnesscpp_c23 PRIVATE -Werror=c++26-extensions)
set_target_properties(
  harnesscpp_c23
  PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  harnesscpp_c23
  PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src"
)
target_link_libraries(
  harnesscpp_c23
  PUBLIC schema-cpp::json CURL::libcurl
  PRIVATE harnesscpp_project_options
)

# Sole production library: synchronous caller-thread Agent, reflected tools,
# and Anthropic / OpenAI-compatible wire providers.
add_library(
  harnesscpp
  STATIC
    src/agent.cpp
    src/describe.cpp
    src/providers/anthropic.cpp
    src/providers/openai.cpp
    src/tool.cpp
)
target_sources(harnesscpp PRIVATE $<TARGET_OBJECTS:harnesscpp_c23>)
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
    "$<BUILD_INTERFACE:harnesscpp_project_options>"
)

set(
  HARNESSCPP_CORE_PUBLIC_HEADERS
  include/harnesscpp/agent.hpp
  include/harnesscpp/config.hpp
  include/harnesscpp/error.hpp
  include/harnesscpp/harnesscpp.hpp
  include/harnesscpp/message.hpp
  include/harnesscpp/tool.hpp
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
  add_library(harnesscpp_testing STATIC testing/src/scripted_server.cpp)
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
    foreach(HARNESSCPP_EXAMPLE IN ITEMS quickstart streaming)
      add_executable(harnesscpp_${HARNESSCPP_EXAMPLE}_example examples/${HARNESSCPP_EXAMPLE}.cpp)
      target_link_libraries(
        harnesscpp_${HARNESSCPP_EXAMPLE}_example
        PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
      )
    endforeach()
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
