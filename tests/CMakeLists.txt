# harness-cpp's test suites. ctest registers each Catch2 suite under a prefix: runtime.,
# machine., protocol., provider., transport., integration., tools., and
# testing. public-api-contract, readme-quickstart, package-smoke, the header
# checks, the multi-TU links, and the tools.compile-fail.* diagnostics checks
# are plain tests. Run one suite with `ctest --test-dir build/dev -R 'runtime\.'`
# and one case with `-R 'event queue coalesces'`.
#
# Rules the suites follow:
# - Test behavior at the seams, not the implementation inside them: the machine,
#   adapter, and transport interfaces. A test that a refactor of the internals
#   breaks was coupled to the wrong thing.
# - Use fakes, not mocks. The scripted server is the fake; it survives refactors
#   and reads as documentation.
# - Stay deterministic. No real sleeps, wall-clock time, or network in unit
#   tests; time is an injected event, so a fake clock tests backoff to the
#   millisecond. Transport and integration tests use loopback HTTP/TLS servers
#   through the public API and harnesscpp::testing::ScriptedServer, and wait for a
#   request, a hold, or a callback, never a sleep. A retry waits in real time, so
#   a delay test checks a lower bound and an upper bound only to catch a hang.
# - Each bug fix lands with a regression test, kept permanently.
# - Test what harness-cpp does. A test that calls only schemacpp:: functions belongs in
#   schemacpp's repository.
#
# The e2e/ smoke needs a live model and runs only through scripts/test-e2e.sh.

FetchContent_Declare(
  Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG 317ac1ed4c0bb6e6b91eafc817e05c488feffcb3
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(Catch2)
foreach(HARNESSCPP_CATCH_TARGET IN ITEMS Catch2 Catch2WithMain)
  target_compile_features("${HARNESSCPP_CATCH_TARGET}" PRIVATE cxx_std_23)
endforeach()
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# Every public header must compile on its own, so each one becomes a lone
# translation unit that includes nothing else, on an object target of its own
# per library. The generated <harnesscpp/version.hpp> lives in the build tree, so the
# include spelling is derived from the last "include/" in each path.
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/generated/header_checks")
function(harnesscpp_add_header_checks TARGET LIBRARY PREFIX)
  add_library("${TARGET}" OBJECT)
  # Keep one translation unit per header even in a unity build.
  set_target_properties("${TARGET}" PROPERTIES UNITY_BUILD OFF)
  target_link_libraries("${TARGET}" PRIVATE "${LIBRARY}" harnesscpp_project_options)
  foreach(HARNESSCPP_HEADER IN LISTS ARGN)
    get_filename_component(HARNESSCPP_HEADER_NAME "${HARNESSCPP_HEADER}" NAME_WE)
    string(REGEX REPLACE "^.*include/" "" HARNESSCPP_HEADER_INCLUDE "${HARNESSCPP_HEADER}")
    set(
      HARNESSCPP_HEADER_CHECK_SOURCE
      "${PROJECT_BINARY_DIR}/generated/header_checks/${PREFIX}${HARNESSCPP_HEADER_NAME}.cpp"
    )
    file(
      GENERATE
      OUTPUT "${HARNESSCPP_HEADER_CHECK_SOURCE}"
      CONTENT "#include <${HARNESSCPP_HEADER_INCLUDE}>\n"
    )
    target_sources("${TARGET}" PRIVATE "${HARNESSCPP_HEADER_CHECK_SOURCE}")
  endforeach()
endfunction()

harnesscpp_add_header_checks(
  harnesscpp_header_checks harness-cpp::harness-cpp ""
  ${HARNESSCPP_CORE_PUBLIC_HEADERS} "${HARNESSCPP_GENERATED_VERSION_HEADER}"
)
if(HARNESSCPP_BUILD_TESTING_SUPPORT)
  harnesscpp_add_header_checks(
    harnesscpp_testing_header_checks harness-cpp::testing "testing_"
    ${HARNESSCPP_TESTING_PUBLIC_HEADERS}
  )
endif()

add_executable(harnesscpp_public_api_contract public_api_contract.cpp)
target_link_libraries(
  harnesscpp_public_api_contract
  PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
)
add_test(NAME public-api-contract COMMAND harnesscpp_public_api_contract)

# The README quickstart links to the standalone example that CI compiles.
add_test(
  NAME readme-quickstart
  COMMAND
    "${CMAKE_COMMAND}"
    "-DREADME=${PROJECT_SOURCE_DIR}/README.md"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/readme_quickstart.cmake"
)

# Install to an isolated prefix and build a consumer using only exported targets.
# This catches accidental dependencies on fetched source/build paths.
if(PROJECT_IS_TOP_LEVEL)
  # A fetched schema-cpp leaves schema-cpp_DIR NOTFOUND; the consumer then finds
  # the copy that was installed into the stage prefix.
  set(schemacpp_package_dir "")
  if(schema-cpp_DIR)
    set(schemacpp_package_dir "${schema-cpp_DIR}")
  endif()
  add_test(
    NAME package-smoke
    COMMAND
      "${CMAKE_COMMAND}"
      "-DHARNESSCPP_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DHARNESSCPP_BINARY_DIR=${PROJECT_BINARY_DIR}"
      "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DTESTING_SUPPORT=${HARNESSCPP_BUILD_TESTING_SUPPORT}"
      "-DSANITIZER=${HARNESSCPP_SANITIZER}"
      "-DDEPENDENCY_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
      "-DDEPENDENCY_DIR=${schemacpp_package_dir}"
      "-DCONFIG=$<CONFIG>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/package_smoke.cmake"
  )
  set_tests_properties(package-smoke PROPERTIES TIMEOUT 180)
endif()

function(harnesscpp_add_catch_suite TARGET)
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
      "Unexpected arguments to harnesscpp_add_catch_suite: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT DEFINED ARG_LIBS)
    set(ARG_LIBS harness-cpp::harness-cpp)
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
    PRIVATE Catch2::Catch2WithMain ${ARG_LIBS} harnesscpp_project_options
  )
  set(HARNESSCPP_DISCOVER_ARGS)
  if(ARG_PREFIX)
    list(APPEND HARNESSCPP_DISCOVER_ARGS TEST_PREFIX "${ARG_PREFIX}")
  endif()
  if(ARG_TIMEOUT)
    list(APPEND HARNESSCPP_DISCOVER_ARGS PROPERTIES TIMEOUT "${ARG_TIMEOUT}")
  endif()
  catch_discover_tests("${TARGET}" ${HARNESSCPP_DISCOVER_ARGS})
endfunction()

# Synchronous Agent acceptance and integration tests: link ONLY harness-cpp::agent
# and the standalone scripted server object (no legacy runtime, worker, turn machine,
# pump, queue, or curl_multi/DNS transport).
if(HARNESSCPP_BUILD_TESTING_SUPPORT)
  harnesscpp_add_catch_suite(
    harnesscpp_agent_tests
    PREFIX "agent."
    LIBS harness-cpp::agent harnesscpp_scripted_server
    TIMEOUT 15
    SOURCES
      agent/agent_acceptance_tests.cpp
      agent/agent_dialect_streaming_tests.cpp
  )

  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(harnesscpp_agent_tls_probe agent/agent_tls_probe.cpp)
  target_link_libraries(
    harnesscpp_agent_tls_probe
    PRIVATE harness-cpp::agent harnesscpp_project_options
  )
  add_test(
    NAME "agent.self-signed TLS is rejected by default and accepted with ca_bundle or opt-out"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/agent/agent_tls_test.py"
      --probe "$<TARGET_FILE:harnesscpp_agent_tls_probe>"
      --cert "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-cert.pem"
      --key "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-key.pem"
  )
  set_tests_properties(
    "agent.self-signed TLS is rejected by default and accepted with ca_bundle or opt-out"
    PROPERTIES TIMEOUT 15
  )
endif()

harnesscpp_add_catch_suite(
  harnesscpp_runtime_tests
  PREFIX "runtime."
  INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
  SOURCES
    runtime/answer_pump_tests.cpp
    runtime/config_tests.cpp
    runtime/conversation_persistence_tests.cpp
    runtime/json_text_tests.cpp
    runtime/message_reflection_tests.cpp
    runtime/pump_regression_tests.cpp
    runtime/queue_tests.cpp
    runtime/runtime_tests.cpp
    runtime/tool_dispatch_tests.cpp
    runtime/tool_pump_tests.cpp
    runtime/tool_registry_tests.cpp
    runtime/worker_tests.cpp
)

# These suites run against harness-cpp::testing's scripted server.
if(HARNESSCPP_BUILD_TESTING_SUPPORT)
  # This suite is a consumer of harness-cpp::testing: it reaches the runtime only through
  # the installed public surface, so it links no private include directory.
  harnesscpp_add_catch_suite(
    harnesscpp_testing_tests
    PREFIX "testing."
    LIBS harness-cpp::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      testing/scripted_server_tests.cpp
      testing/typed_answer_tests.cpp
  )

  # The offline examples check the exchange and signal failure with their exit code.
  if(HARNESSCPP_BUILD_EXAMPLES)
    add_test(
      NAME "testing.scripted consumer example"
      COMMAND harnesscpp_scripted_testing_example
    )
    add_test(
      NAME "testing.typed payloads example"
      COMMAND harnesscpp_typed_payloads_example
    )
    set_tests_properties(
      "testing.scripted consumer example" "testing.typed payloads example"
      PROPERTIES TIMEOUT 15
    )
  endif()

  harnesscpp_add_catch_suite(
    harnesscpp_transport_tests
    PREFIX "transport."
    LIBS harness-cpp::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      transport/curl_transport_tests.cpp
      transport/transport_policy_tests.cpp
  )

  # The suite drives the public API against harness-cpp::testing's scripted server, so
  # it has no private include directory.
  harnesscpp_add_catch_suite(
    harnesscpp_harness_integration_tests
    PREFIX "integration."
    LIBS harness-cpp::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      integration/cancel_tests.cpp
      integration/claude_loop_tests.cpp
      integration/concurrency_tests.cpp
      integration/conversation_config_tests.cpp
      integration/curl_harness_tests.cpp
      integration/harness_edge_tests.cpp
      integration/harness_tests.cpp
      integration/openai_integration_tests.cpp
      integration/persistence_during_turn_tests.cpp
      integration/provider_failure_tests.cpp
      integration/retry_timing_tests.cpp
      integration/runtime_edge_tests.cpp
      integration/tool_loop_tests.cpp
  )

  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(harnesscpp_tls_probe integration/tls_probe.cpp)
  target_link_libraries(
    harnesscpp_tls_probe
    PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
  )
  # The self-signed key is a disposable test key that protects nothing.
  add_test(
    NAME "integration.self-signed TLS is rejected unless explicitly disabled"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/integration/tls_server_test.py"
      --probe "$<TARGET_FILE:harnesscpp_tls_probe>"
      --cert "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-cert.pem"
      --key "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-key.pem"
  )
  set_tests_properties(
    "integration.self-signed TLS is rejected unless explicitly disabled"
    PROPERTIES TIMEOUT 15
  )
endif()

# The turn machine includes the public message model, whose blocks carry P3394
# annotations, so its tests are C++26 and take the machine from harnesscpp itself.
harnesscpp_add_catch_suite(
  harnesscpp_turn_machine_tests
  PREFIX "machine."
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  SOURCES
    machine/retry_tests.cpp
    machine/tool_budget_tests.cpp
    machine/tool_loop_tests.cpp
    machine/turn_machine_tests.cpp
    machine/typed_answer_tests.cpp
)

# The end-to-end smoke drives a live Anthropic or OpenAI-compatible server
# through the public API. It is a plain executable with no ctest registration on
# purpose: scripts/test-e2e.sh builds and runs it on demand.
# No per-commit gate depends on a live model.
add_executable(harnesscpp_e2e_smoke EXCLUDE_FROM_ALL e2e/live_smoke.cpp)
set_target_properties(
  harnesscpp_e2e_smoke
  PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/e2e"
)
target_link_libraries(
  harnesscpp_e2e_smoke
  PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
)

harnesscpp_add_catch_suite(
  harnesscpp_sse_tests
  PREFIX "protocol."
  CXX_STANDARD 23
  LIBS harnesscpp_core_kernel
  INCLUDES "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/src"
  SOURCES protocol/sse_tests.cpp
)

harnesscpp_add_catch_suite(
  harnesscpp_provider_tests
  PREFIX "provider."
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  DEFINITIONS
    "HARNESSCPP_ANTHROPIC_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/anthropic\""
    "HARNESSCPP_OPENAI_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/openai\""
  SOURCES
    provider/answer_schema_tests.cpp
    provider/anthropic_edge_tests.cpp
    provider/openai_request_tests.cpp
    provider/openai_stream_tests.cpp
    provider/provider_tests.cpp
    provider/request_encoding_tests.cpp
    provider/stream_tests.cpp
    provider/tool_boundary_tests.cpp
)

file(
  GLOB
  HARNESSCPP_TOOL_TEST_SOURCES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp"
)
if(HARNESSCPP_TOOL_TEST_SOURCES)
  harnesscpp_add_catch_suite(
    harnesscpp_tool_tests
    PREFIX "tools."
    INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
    SOURCES ${HARNESSCPP_TOOL_TEST_SOURCES}
  )
endif()

# A registration must generate code from the declarations its own translation
# unit sees (a namespace's tools, a function's parameter names and annotations),
# however the linker orders the units, so the same program is linked in both
# orders.
foreach(HARNESSCPP_LINK_ORDER IN ITEMS a_then_b b_then_a)
  if(HARNESSCPP_LINK_ORDER STREQUAL "a_then_b")
    set(HARNESSCPP_MULTI_TU_UNITS tools_a.cpp tools_b.cpp)
  else()
    set(HARNESSCPP_MULTI_TU_UNITS tools_b.cpp tools_a.cpp)
  endif()
  list(TRANSFORM HARNESSCPP_MULTI_TU_UNITS PREPEND "tools/multi_tu/")
  add_executable(
    harnesscpp_multi_tu_${HARNESSCPP_LINK_ORDER}
    tools/multi_tu/main.cpp
    ${HARNESSCPP_MULTI_TU_UNITS}
  )
  target_link_libraries(
    harnesscpp_multi_tu_${HARNESSCPP_LINK_ORDER}
    PRIVATE harness-cpp::harness-cpp harnesscpp_project_options
  )
  add_test(
    NAME "tools.multi-tu-${HARNESSCPP_LINK_ORDER}"
    COMMAND harnesscpp_multi_tu_${HARNESSCPP_LINK_ORDER}
  )
endforeach()

function(
  harnesscpp_add_compile_fail_test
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

harnesscpp_add_compile_fail_test(
  unsupported-arguments
  unsupported_arguments.cpp
  "does not satisfy schemacpp::ToolArguments: UnsupportedArguments::value: char is a character type"
)

# Reflected tool declarations: each rejection names the function, member, or
# namespace at fault and the reason.
harnesscpp_add_compile_fail_test(
  toolbox-without-tools
  toolbox_without_tools.cpp
  "Lamp does not satisfy schemacpp::Toolbox: Lamp declares no function annotated with schemacpp::tool"
)
harnesscpp_add_compile_fail_test(
  tool-on-non-function
  tool_on_non_function.cpp
  "harnesscpp::ToolRegistry::add<^^lamp_tools>(): lamp_tools::brightness carries schemacpp::tool, which applies to functions"
)
harnesscpp_add_compile_fail_test(
  borrowed-toolbox
  borrowed_toolbox.cpp
  "Lamp is passed as an lvalue: ToolRegistry::add(Toolbox&&) takes ownership of a toolbox"
)
# A pre-bound source that add() cannot adopt is refused with the rule, in any
# position, not by a failed copy deep in the standard library.
foreach(HARNESSCPP_BAD_SOURCE IN ITEMS borrowed foreign)
  harnesscpp_add_compile_fail_test(
    ${HARNESSCPP_BAD_SOURCE}-tool-source
    ${HARNESSCPP_BAD_SOURCE}_tool_source.cpp
    "ToolRegistry::add takes ownership of pre-bound schemacpp tools: every argument must be a BoundTool, a std::vector of them or a ToolSet, bound with no context or with harnesscpp::ToolCallContext, and moved in with std::move"
  )
endforeach()
# A typed answer is always a JSON object, so an answer type is held to ToolArguments.
harnesscpp_add_compile_fail_test(
  scalar-answer
  scalar_answer.cpp
  "int does not satisfy schemacpp::ToolArguments: int is not a plain aggregate"
)
# A type that the providers' strict modes cannot describe names the member at fault.
harnesscpp_add_compile_fail_test(
  strict-answer
  strict_answer.cpp
  "Inventory has no strict schema: Inventory::counts"
)
