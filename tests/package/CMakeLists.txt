cmake_minimum_required(VERSION 3.30)
project(harnesscpp_package_consumer LANGUAGES CXX)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(HARNESSCPP_FIND_ARGS)
if(HARNESSCPP_PACKAGE_PREFIX)
  get_filename_component(staged_prefix "${HARNESSCPP_PACKAGE_PREFIX}" ABSOLUTE)
  unset(harness-cpp_DIR CACHE)
  set(HARNESSCPP_FIND_ARGS PATHS "${staged_prefix}" NO_DEFAULT_PATH)

  find_package(harness-cpp 0.15 CONFIG QUIET ${HARNESSCPP_FIND_ARGS})
  if(harness-cpp_FOUND)
    message(
      FATAL_ERROR
      "Staged 0.16 package at ${staged_prefix} must not satisfy find_package(harness-cpp 0.15)"
    )
  endif()
  unset(harness-cpp_DIR CACHE)
endif()

if(TESTING_SUPPORT)
  find_package(harness-cpp 0.16 CONFIG REQUIRED COMPONENTS testing ${HARNESSCPP_FIND_ARGS})
else()
  find_package(harness-cpp 0.16 CONFIG REQUIRED ${HARNESSCPP_FIND_ARGS})
endif()

if(HARNESSCPP_PACKAGE_PREFIX)
  cmake_path(
    IS_PREFIX staged_prefix "${harness-cpp_DIR}" NORMALIZE
    harnesscpp_from_stage
  )
  if(NOT harnesscpp_from_stage)
    message(
      FATAL_ERROR
      "Expected harness-cpp_DIR (${harness-cpp_DIR}) under staged prefix ${staged_prefix}"
    )
  endif()
endif()

# Compile and run the public JSON helpers without the reflection target's flags.
add_executable(json_consumer json.cpp)
target_link_libraries(json_consumer PRIVATE schema-cpp::json)
set_target_properties(
  json_consumer
  PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
)
target_compile_options(json_consumer PRIVATE -Werror=c++26-extensions)

add_executable(harnesscpp_package_consumer main.cpp)
target_link_libraries(harnesscpp_package_consumer PRIVATE harness-cpp::harness-cpp)
if(TESTING_SUPPORT)
  target_link_libraries(harnesscpp_package_consumer PRIVATE harness-cpp::testing)
  target_compile_definitions(harnesscpp_package_consumer PRIVATE TESTING_SUPPORT)
endif()

# Sanitizer flags are deliberately not part of harness-cpp's installed interface.
foreach(consumer_target IN ITEMS json_consumer harnesscpp_package_consumer)
  if(SANITIZER STREQUAL "address-undefined")
    target_compile_options("${consumer_target}" PRIVATE -fsanitize=address,undefined)
    target_link_options("${consumer_target}" PRIVATE -fsanitize=address,undefined)
  elseif(SANITIZER STREQUAL "thread")
    target_compile_options("${consumer_target}" PRIVATE -fsanitize=thread)
    target_link_options("${consumer_target}" PRIVATE -fsanitize=thread)
  endif()
endforeach()

enable_testing()
add_test(NAME installed-json-consumer COMMAND json_consumer)
add_test(NAME installed-consumer COMMAND harnesscpp_package_consumer)
