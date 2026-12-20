cmake_minimum_required(VERSION 3.30)
project(harnesscpp_package_consumer LANGUAGES CXX)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(TESTING_SUPPORT)
  find_package(harnesscpp CONFIG REQUIRED COMPONENTS testing)
else()
  find_package(harnesscpp CONFIG REQUIRED)
endif()

# Compile the public JSON helpers without the reflection target's flags.
add_library(json_consumer OBJECT json.cpp)
target_link_libraries(json_consumer PRIVATE schemacpp::json)
set_target_properties(json_consumer PROPERTIES CXX_STANDARD 23 CXX_EXTENSIONS OFF)

add_executable(harnesscpp_package_consumer main.cpp)
target_link_libraries(harnesscpp_package_consumer PRIVATE harnesscpp::harnesscpp)
if(TESTING_SUPPORT)
  target_link_libraries(harnesscpp_package_consumer PRIVATE harnesscpp::testing)
  target_compile_definitions(harnesscpp_package_consumer PRIVATE TESTING_SUPPORT)
endif()

# Sanitizer flags are deliberately not part of harnesscpp's installed interface.
if(SANITIZER STREQUAL "address-undefined")
  target_compile_options(harnesscpp_package_consumer PRIVATE -fsanitize=address,undefined)
  target_link_options(harnesscpp_package_consumer PRIVATE -fsanitize=address,undefined)
elseif(SANITIZER STREQUAL "thread")
  target_compile_options(harnesscpp_package_consumer PRIVATE -fsanitize=thread)
  target_link_options(harnesscpp_package_consumer PRIVATE -fsanitize=thread)
endif()

enable_testing()
add_test(NAME installed-consumer COMMAND harnesscpp_package_consumer)
