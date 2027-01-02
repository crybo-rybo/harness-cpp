cmake_minimum_required(VERSION 3.30)
project(harnesscpp_package_consumer LANGUAGES CXX)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(TESTING_SUPPORT)
  find_package(harness-cpp CONFIG REQUIRED COMPONENTS testing)
else()
  find_package(harness-cpp CONFIG REQUIRED)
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

add_executable(agent_quickstart_consumer agent_quickstart.cpp)
target_link_libraries(agent_quickstart_consumer PRIVATE harness-cpp::agent)

# Sanitizer flags are deliberately not part of harness-cpp's installed interface.
foreach(
  consumer_target
  IN ITEMS json_consumer harnesscpp_package_consumer agent_quickstart_consumer
)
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
add_test(NAME installed-agent-consumer COMMAND agent_quickstart_consumer)
