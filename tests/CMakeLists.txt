# harness.cpp test suites. Run one suite with `ctest --test-dir build/dev -R '^agent\.'`.

FetchContent_Declare(
  Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG 317ac1ed4c0bb6e6b91eafc817e05c488feffcb3
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(Catch2)
foreach(HARNESS_CATCH_TARGET IN ITEMS Catch2 Catch2WithMain)
  target_compile_features("${HARNESS_CATCH_TARGET}" PRIVATE cxx_std_23)
endforeach()
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# Every public header must compile standalone.
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/generated/header_checks")
function(harness_add_header_checks TARGET LIBRARY PREFIX)
  add_library("${TARGET}" OBJECT)
  set_target_properties("${TARGET}" PROPERTIES UNITY_BUILD OFF)
  target_link_libraries("${TARGET}" PRIVATE "${LIBRARY}" harness_project_options)
  foreach(HARNESS_HEADER IN LISTS ARGN)
    get_filename_component(HARNESS_HEADER_NAME "${HARNESS_HEADER}" NAME_WE)
    string(REGEX REPLACE "^.*include/" "" HARNESS_HEADER_INCLUDE "${HARNESS_HEADER}")
    set(
      HARNESS_HEADER_CHECK_SOURCE
      "${PROJECT_BINARY_DIR}/generated/header_checks/${PREFIX}${HARNESS_HEADER_NAME}.cpp"
    )
    file(
      GENERATE
      OUTPUT "${HARNESS_HEADER_CHECK_SOURCE}"
      CONTENT "#include <${HARNESS_HEADER_INCLUDE}>\n"
    )
    target_sources("${TARGET}" PRIVATE "${HARNESS_HEADER_CHECK_SOURCE}")
  endforeach()
endfunction()

harness_add_header_checks(
  harness_header_checks harness::harness ""
  ${HARNESS_CORE_PUBLIC_HEADERS} "${HARNESS_GENERATED_VERSION_HEADER}"
)
if(HARNESS_BUILD_TESTING_SUPPORT)
  harness_add_header_checks(
    harness_testing_header_checks harness::testing "testing_"
    ${HARNESS_TESTING_PUBLIC_HEADERS}
  )
endif()

add_executable(harness_public_api_contract public_api_contract.cpp)
target_link_libraries(
  harness_public_api_contract
  PRIVATE harness::harness harness_project_options
)
add_test(NAME public-api-contract COMMAND harness_public_api_contract)

add_test(
  NAME readme-quickstart
  COMMAND
    "${CMAKE_COMMAND}"
    "-DREADME=${PROJECT_SOURCE_DIR}/README.md"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/readme_quickstart.cmake"
)

if(PROJECT_IS_TOP_LEVEL)
  set(schemacpp_package_dir "")
  if(schema-cpp_DIR)
    set(schemacpp_package_dir "${schema-cpp_DIR}")
  endif()
  add_test(
    NAME package-smoke
    COMMAND
      "${CMAKE_COMMAND}"
      "-DHARNESS_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DHARNESS_BINARY_DIR=${PROJECT_BINARY_DIR}"
      "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DTESTING_SUPPORT=${HARNESS_BUILD_TESTING_SUPPORT}"
      "-DSANITIZER=${HARNESS_SANITIZER}"
      "-DDEPENDENCY_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
      "-DDEPENDENCY_DIR=${schemacpp_package_dir}"
      "-DCONFIG=$<CONFIG>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/package_smoke.cmake"
  )
  set_tests_properties(package-smoke PROPERTIES TIMEOUT 180)
endif()

function(harness_add_catch_suite TARGET)
  cmake_parse_arguments(
    ARG
    ""
    "PREFIX;CXX_STANDARD;TIMEOUT"
    "SOURCES;LIBS;INCLUDES;DEFINITIONS"
    ${ARGN}
  )
  if(ARG_UNPARSED_ARGUMENTS)
    message(
      FATAL_ERROR
      "Unexpected arguments to harness_add_catch_suite: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT DEFINED ARG_LIBS)
    set(ARG_LIBS harness::harness)
  endif()
  add_executable("${TARGET}" ${ARG_SOURCES})
  if(ARG_CXX_STANDARD)
    target_compile_features("${TARGET}" PRIVATE "cxx_std_${ARG_CXX_STANDARD}")
  endif()
  if(ARG_INCLUDES)
    target_include_directories("${TARGET}" PRIVATE ${ARG_INCLUDES})
  endif()
  if(ARG_DEFINITIONS)
    target_compile_definitions("${TARGET}" PRIVATE ${ARG_DEFINITIONS})
  endif()
  target_link_libraries(
    "${TARGET}"
    PRIVATE Catch2::Catch2WithMain ${ARG_LIBS} harness_project_options
  )
  set(HARNESS_DISCOVER_ARGS)
  if(ARG_PREFIX)
    list(APPEND HARNESS_DISCOVER_ARGS TEST_PREFIX "${ARG_PREFIX}")
  endif()
  if(ARG_TIMEOUT)
    list(APPEND HARNESS_DISCOVER_ARGS PROPERTIES TIMEOUT "${ARG_TIMEOUT}")
  endif()
  catch_discover_tests("${TARGET}" ${HARNESS_DISCOVER_ARGS})
endfunction()

# Synchronous Agent acceptance, dual-dialect, streaming, and TLS suites.
if(HARNESS_BUILD_TESTING_SUPPORT)
  harness_add_catch_suite(
    harness_agent_tests
    PREFIX "agent."
    LIBS harness::testing
    TIMEOUT 15
    SOURCES
      agent/agent_acceptance_tests.cpp
      agent/agent_dialect_streaming_tests.cpp
  )

  harness_add_catch_suite(
    harness_testing_tests
    PREFIX "testing."
    LIBS harness::testing
    TIMEOUT 15
    SOURCES
      testing/scripted_server_tests.cpp
  )

  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(harness_agent_tls_probe agent/agent_tls_probe.cpp)
  target_link_libraries(
    harness_agent_tls_probe
    PRIVATE harness::harness harness_project_options
  )
  add_test(
    NAME "agent.self-signed TLS is rejected by default and accepted with ca_bundle or opt-out"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/agent/agent_tls_test.py"
      --probe "$<TARGET_FILE:harness_agent_tls_probe>"
      --cert "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-cert.pem"
      --key "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-key.pem"
  )
  set_tests_properties(
    "agent.self-signed TLS is rejected by default and accepted with ca_bundle or opt-out"
    PROPERTIES TIMEOUT 15
  )
endif()

# Reflection-free C++23 SSE protocol tests.
harness_add_catch_suite(
  harness_sse_tests
  PREFIX "protocol."
  CXX_STANDARD 23
  LIBS harness_c23
  INCLUDES "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/src"
  SOURCES protocol/sse_tests.cpp
)

# Unit tests for JSON text helpers, HTTP policy/blocking errors, and message reflection.
set(HARNESS_UNIT_LIBS harness::harness CURL::libcurl)
if(HARNESS_BUILD_TESTING_SUPPORT)
  set(HARNESS_UNIT_LIBS harness::testing CURL::libcurl)
endif()
harness_add_catch_suite(
  harness_unit_tests
  PREFIX "unit."
  LIBS ${HARNESS_UNIT_LIBS}
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  TIMEOUT 15
  SOURCES
    unit/http_policy_tests.cpp
    unit/json_text_tests.cpp
    unit/message_reflection_tests.cpp
)
if(HARNESS_BUILD_TESTING_SUPPORT)
  target_compile_definitions(harness_unit_tests PRIVATE HARNESS_HAS_SCRIPTED_SERVER)
endif()

# Provider request encoding, stream decoding, edge cases, and tool boundaries.
harness_add_catch_suite(
  harness_provider_tests
  PREFIX "provider."
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  DEFINITIONS
    "HARNESS_ANTHROPIC_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/anthropic\""
    "HARNESS_OPENAI_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/openai\""
  SOURCES
    provider/anthropic_edge_tests.cpp
    provider/openai_request_tests.cpp
    provider/openai_stream_tests.cpp
    provider/provider_tests.cpp
    provider/request_encoding_tests.cpp
    provider/stream_tests.cpp
    provider/tool_boundary_tests.cpp
)

# Reflected tool registration, dispatch, multi-TU link order, and compile-fail diagnostics.
harness_add_catch_suite(
  harness_tool_tests
  PREFIX "tools."
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  SOURCES tools/tool_tests.cpp
)

foreach(HARNESS_LINK_ORDER IN ITEMS a_then_b b_then_a)
  if(HARNESS_LINK_ORDER STREQUAL "a_then_b")
    set(HARNESS_MULTI_TU_UNITS tools_a.cpp tools_b.cpp)
  else()
    set(HARNESS_MULTI_TU_UNITS tools_b.cpp tools_a.cpp)
  endif()
  list(TRANSFORM HARNESS_MULTI_TU_UNITS PREPEND "tools/multi_tu/")
  add_executable(
    harness_multi_tu_${HARNESS_LINK_ORDER}
    tools/multi_tu/main.cpp
    ${HARNESS_MULTI_TU_UNITS}
  )
  target_link_libraries(
    harness_multi_tu_${HARNESS_LINK_ORDER}
    PRIVATE harness::harness harness_project_options
  )
  add_test(
    NAME "tools.multi-tu-${HARNESS_LINK_ORDER}"
    COMMAND harness_multi_tu_${HARNESS_LINK_ORDER}
  )
endforeach()

function(
  harness_add_compile_fail_test
  TEST_NAME
  SOURCE_NAME
  EXPECTED_SUBSTRING
)
  add_test(
    NAME "tools.compile-fail.${TEST_NAME}"
    COMMAND
      "${CMAKE_COMMAND}"
      "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DSOURCE_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_fail/${SOURCE_NAME}"
      "-DPROJECT_INCLUDE_DIR=${PROJECT_SOURCE_DIR}/include"
      "-DDEPENDENCY_INCLUDE_DIRS=$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:schema-cpp::schema-cpp,INTERFACE_INCLUDE_DIRECTORIES>>"
      "-DEXPECTED_SUBSTRING=${EXPECTED_SUBSTRING}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ExpectCompileFailure.cmake"
  )
endfunction()

harness_add_compile_fail_test(
  tool-on-non-function
  tool_on_non_function.cpp
  "harness::ToolRegistry::add<^^lamp_tools>(): lamp_tools::brightness carries schemacpp::tool, which applies to functions"
)
harness_add_compile_fail_test(
  unsupported-parameter
  unsupported_parameter.cpp
  "char is a character type"
)

# Live smoke executable (built on demand only, never run under ctest).
add_executable(harness_e2e_smoke EXCLUDE_FROM_ALL e2e/live_smoke.cpp)
set_target_properties(
  harness_e2e_smoke
  PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/e2e"
)
target_link_libraries(
  harness_e2e_smoke
  PRIVATE harness::harness harness_project_options
)
