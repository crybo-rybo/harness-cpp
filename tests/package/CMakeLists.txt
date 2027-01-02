cmake_minimum_required(VERSION 3.30)
project(harness_package_consumer LANGUAGES CXX)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(HARNESS_FIND_ARGS)
if(HARNESS_PACKAGE_PREFIX)
  get_filename_component(staged_prefix "${HARNESS_PACKAGE_PREFIX}" ABSOLUTE)
  set(HARNESS_FIND_ARGS PATHS "${staged_prefix}" NO_DEFAULT_PATH)

  unset(harness_DIR CACHE)
  find_package(harness 0.16 CONFIG QUIET ${HARNESS_FIND_ARGS})
  if(harness_FOUND)
    message(
      FATAL_ERROR
      "Staged 0.17 package at ${staged_prefix} must not satisfy find_package(harness 0.16)"
    )
  endif()

  foreach(legacy_pkg IN ITEMS harness-cpp harnesscpp)
    unset(${legacy_pkg}_DIR CACHE)
    find_package(${legacy_pkg} CONFIG QUIET ${HARNESS_FIND_ARGS})
    if(${legacy_pkg}_FOUND)
      message(
        FATAL_ERROR
        "Staged 0.17 package at ${staged_prefix} must not install legacy package ${legacy_pkg}"
      )
    endif()
    unset(${legacy_pkg}_DIR CACHE)
  endforeach()

  unset(harness_DIR CACHE)
endif()

if(TESTING_SUPPORT)
  find_package(harness 0.17 CONFIG REQUIRED COMPONENTS testing ${HARNESS_FIND_ARGS})
else()
  find_package(harness 0.17 CONFIG REQUIRED ${HARNESS_FIND_ARGS})
endif()

if(HARNESS_PACKAGE_PREFIX)
  cmake_path(
    IS_PREFIX staged_prefix "${harness_DIR}" NORMALIZE
    harness_from_stage
  )
  if(NOT harness_from_stage)
    message(
      FATAL_ERROR
      "Expected harness_DIR (${harness_DIR}) under staged prefix ${staged_prefix}"
    )
  endif()
endif()

# Verify no legacy target aliases were exported.
foreach(legacy_target IN ITEMS harness-cpp::harness-cpp harnesscpp::harnesscpp harness-cpp::testing harnesscpp::testing)
  if(TARGET ${legacy_target})
    message(FATAL_ERROR "Legacy target alias must not exist: ${legacy_target}")
  endif()
endforeach()

# Compile and run the public JSON helpers without the reflection target's flags.
add_executable(json_consumer json.cpp)
target_link_libraries(json_consumer PRIVATE schema-cpp::json)
set_target_properties(
  json_consumer
  PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
)
target_compile_options(json_consumer PRIVATE -Werror=c++26-extensions)

add_executable(harness_package_consumer main.cpp)
target_link_libraries(harness_package_consumer PRIVATE harness::harness)
if(TESTING_SUPPORT)
  target_link_libraries(harness_package_consumer PRIVATE harness::testing)
  target_compile_definitions(harness_package_consumer PRIVATE TESTING_SUPPORT)
endif()

# Sanitizer flags are deliberately not part of harness.cpp's installed interface.
foreach(consumer_target IN ITEMS json_consumer harness_package_consumer)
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
add_test(NAME installed-consumer COMMAND harness_package_consumer)
