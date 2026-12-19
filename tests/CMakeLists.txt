# Scry's test suites. ctest registers each Catch2 suite under a prefix: runtime.,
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
#   through the public API and scry::testing::ScriptedServer, and wait for a
#   request, a hold, or a callback, never a sleep. A retry waits in real time, so
#   a delay test checks a lower bound and an upper bound only to catch a hang.
# - Each bug fix lands with a regression test, kept permanently.
# - Test what Scry does. A test that calls only scrydantic:: functions belongs in
#   Scrydantic's repository.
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
foreach(SCRY_CATCH_TARGET IN ITEMS Catch2 Catch2WithMain)
  target_compile_features("${SCRY_CATCH_TARGET}" PRIVATE cxx_std_23)
endforeach()
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# Every public header must compile on its own, so each one becomes a lone
# translation unit that includes nothing else, on an object target of its own
# per library. The generated <scry/version.hpp> lives in the build tree, so the
# include spelling is derived from the last "include/" in each path.
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/generated/header_checks")
function(scry_add_header_checks TARGET LIBRARY PREFIX)
  add_library("${TARGET}" OBJECT)
  # Keep one translation unit per header even in a unity build.
  set_target_properties("${TARGET}" PROPERTIES UNITY_BUILD OFF)
  target_link_libraries("${TARGET}" PRIVATE "${LIBRARY}" scry_project_options)
  foreach(SCRY_HEADER IN LISTS ARGN)
    get_filename_component(SCRY_HEADER_NAME "${SCRY_HEADER}" NAME_WE)
    string(REGEX REPLACE "^.*include/" "" SCRY_HEADER_INCLUDE "${SCRY_HEADER}")
    set(
      SCRY_HEADER_CHECK_SOURCE
      "${PROJECT_BINARY_DIR}/generated/header_checks/${PREFIX}${SCRY_HEADER_NAME}.cpp"
    )
    file(
      GENERATE
      OUTPUT "${SCRY_HEADER_CHECK_SOURCE}"
      CONTENT "#include <${SCRY_HEADER_INCLUDE}>\n"
    )
    target_sources("${TARGET}" PRIVATE "${SCRY_HEADER_CHECK_SOURCE}")
  endforeach()
endfunction()

scry_add_header_checks(
  scry_header_checks scry::scry ""
  ${SCRY_CORE_PUBLIC_HEADERS} "${SCRY_GENERATED_VERSION_HEADER}"
)
if(SCRY_BUILD_TESTING_SUPPORT)
  scry_add_header_checks(
    scry_testing_header_checks scry::testing "testing_"
    ${SCRY_TESTING_PUBLIC_HEADERS}
  )
endif()

add_executable(scry_public_api_contract public_api_contract.cpp)
target_link_libraries(
  scry_public_api_contract
  PRIVATE scry::scry scry_project_options
)
add_test(NAME public-api-contract COMMAND scry_public_api_contract)

# The README's code block must match examples/quickstart.cpp, which CI compiles.
add_test(
  NAME readme-quickstart
  COMMAND
    "${CMAKE_COMMAND}"
    "-DREADME=${PROJECT_SOURCE_DIR}/README.md"
    "-DEXAMPLE=${PROJECT_SOURCE_DIR}/examples/quickstart.cpp"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/readme_quickstart.cmake"
)

# Install to an isolated prefix and build a consumer using only exported targets.
# This catches accidental dependencies on fetched source/build paths.
if(PROJECT_IS_TOP_LEVEL)
  # A fetched Scrydantic leaves scrydantic_DIR NOTFOUND; the consumer then finds
  # the copy that was installed into the stage prefix.
  set(scrydantic_package_dir "")
  if(scrydantic_DIR)
    set(scrydantic_package_dir "${scrydantic_DIR}")
  endif()
  add_test(
    NAME package-smoke
    COMMAND
      "${CMAKE_COMMAND}"
      "-DSCRY_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DSCRY_BINARY_DIR=${PROJECT_BINARY_DIR}"
      "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DTESTING_SUPPORT=${SCRY_BUILD_TESTING_SUPPORT}"
      "-DSANITIZER=${SCRY_SANITIZER}"
      "-DDEPENDENCY_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
      "-DDEPENDENCY_DIR=${scrydantic_package_dir}"
      "-DCONFIG=$<CONFIG>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/package_smoke.cmake"
  )
  set_tests_properties(package-smoke PROPERTIES TIMEOUT 180)
endif()

function(scry_add_catch_suite TARGET)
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
      "Unexpected arguments to scry_add_catch_suite: ${ARG_UNPARSED_ARGUMENTS}"
    )
  endif()
  if(NOT DEFINED ARG_LIBS)
    set(ARG_LIBS scry::scry)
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
    PRIVATE Catch2::Catch2WithMain ${ARG_LIBS} scry_project_options
  )
  set(SCRY_DISCOVER_ARGS)
  if(ARG_PREFIX)
    list(APPEND SCRY_DISCOVER_ARGS TEST_PREFIX "${ARG_PREFIX}")
  endif()
  if(ARG_TIMEOUT)
    list(APPEND SCRY_DISCOVER_ARGS PROPERTIES TIMEOUT "${ARG_TIMEOUT}")
  endif()
  catch_discover_tests("${TARGET}" ${SCRY_DISCOVER_ARGS})
endfunction()

scry_add_catch_suite(
  scry_runtime_tests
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
)

# These suites run against scry::testing's scripted server.
if(SCRY_BUILD_TESTING_SUPPORT)
  # This suite is a consumer of scry::testing: it reaches the runtime only through
  # the installed public surface, so it links no private include directory.
  scry_add_catch_suite(
    scry_testing_tests
    PREFIX "testing."
    LIBS scry::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      testing/scripted_server_tests.cpp
      testing/typed_answer_tests.cpp
  )

  # Examples are configured before tests, so the consumer-shaped example is
  # already a target here when examples are enabled; its exit code is the result.
  if(TARGET scry_scripted_testing_example)
    add_test(
      NAME "testing.scripted consumer example"
      COMMAND scry_scripted_testing_example
    )
    set_tests_properties(
      "testing.scripted consumer example"
      PROPERTIES TIMEOUT 15
    )
  endif()

  scry_add_catch_suite(
    scry_transport_tests
    PREFIX "transport."
    LIBS scry::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      transport/curl_transport_tests.cpp
      transport/transport_policy_tests.cpp
  )

  # The suite drives the public API against scry::testing's scripted server, so
  # it has no private include directory.
  scry_add_catch_suite(
    scry_harness_integration_tests
    PREFIX "integration."
    LIBS scry::testing
    INCLUDES "${PROJECT_SOURCE_DIR}/tests"
    TIMEOUT 15
    SOURCES
      integration/curl_harness_tests.cpp
      integration/harness_edge_tests.cpp
      integration/harness_tests.cpp
      integration/openai_integration_tests.cpp
      integration/persistence_during_turn_tests.cpp
      integration/retry_timing_tests.cpp
      integration/runtime_edge_tests.cpp
      integration/tool_loop_tests.cpp
  )

  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(scry_tls_probe integration/tls_probe.cpp)
  target_link_libraries(
    scry_tls_probe
    PRIVATE scry::scry scry_project_options
  )
  # The self-signed key is a disposable test key that protects nothing.
  add_test(
    NAME "integration.self-signed TLS is rejected unless explicitly disabled"
    COMMAND
      "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/integration/tls_server_test.py"
      --probe "$<TARGET_FILE:scry_tls_probe>"
      --cert "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-cert.pem"
      --key "${PROJECT_SOURCE_DIR}/tests/fixtures/tls/self-signed-key.pem"
  )
  set_tests_properties(
    "integration.self-signed TLS is rejected unless explicitly disabled"
    PROPERTIES TIMEOUT 15
  )
endif()

# The turn machine includes the public message model, whose blocks carry P3394
# annotations, so its tests are C++26 and take the machine from scry itself.
scry_add_catch_suite(
  scry_turn_machine_tests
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
add_executable(scry_e2e_smoke EXCLUDE_FROM_ALL e2e/live_smoke.cpp)
set_target_properties(
  scry_e2e_smoke
  PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/e2e"
)
target_link_libraries(
  scry_e2e_smoke
  PRIVATE scry::scry scry_project_options
)

scry_add_catch_suite(
  scry_sse_tests
  PREFIX "protocol."
  CXX_STANDARD 23
  LIBS scry_kernel
  INCLUDES "${PROJECT_SOURCE_DIR}/include" "${PROJECT_SOURCE_DIR}/src"
  SOURCES protocol/sse_tests.cpp
)

scry_add_catch_suite(
  scry_provider_tests
  PREFIX "provider."
  INCLUDES "${PROJECT_SOURCE_DIR}/src"
  DEFINITIONS
    "SCRY_ANTHROPIC_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/anthropic\""
    "SCRY_OPENAI_FIXTURE_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/openai\""
  SOURCES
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
  SCRY_TOOL_TEST_SOURCES
  CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp"
)
if(SCRY_TOOL_TEST_SOURCES)
  scry_add_catch_suite(
    scry_tool_tests
    PREFIX "tools."
    INCLUDES "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
    SOURCES ${SCRY_TOOL_TEST_SOURCES}
  )
endif()

# A registration must generate code from the declarations its own translation
# unit sees (a namespace's tools, a function's parameter names and annotations),
# however the linker orders the units, so the same program is linked in both
# orders.
foreach(SCRY_LINK_ORDER IN ITEMS a_then_b b_then_a)
  if(SCRY_LINK_ORDER STREQUAL "a_then_b")
    set(SCRY_MULTI_TU_UNITS tools_a.cpp tools_b.cpp)
  else()
    set(SCRY_MULTI_TU_UNITS tools_b.cpp tools_a.cpp)
  endif()
  list(TRANSFORM SCRY_MULTI_TU_UNITS PREPEND "tools/multi_tu/")
  add_executable(
    scry_multi_tu_${SCRY_LINK_ORDER}
    tools/multi_tu/main.cpp
    ${SCRY_MULTI_TU_UNITS}
  )
  target_link_libraries(
    scry_multi_tu_${SCRY_LINK_ORDER}
    PRIVATE scry::scry scry_project_options
  )
  add_test(
    NAME "tools.multi-tu-${SCRY_LINK_ORDER}"
    COMMAND scry_multi_tu_${SCRY_LINK_ORDER}
  )
endforeach()

function(
  scry_add_compile_fail_test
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
      "-DDEPENDENCY_INCLUDE_DIRS=$<REMOVE_DUPLICATES:$<TARGET_PROPERTY:scrydantic::scrydantic,INTERFACE_INCLUDE_DIRECTORIES>>"
      "-DEXPECTED_SUBSTRING=${EXPECTED_SUBSTRING}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ExpectCompileFailure.cmake"
  )
endfunction()

scry_add_compile_fail_test(
  unsupported-arguments
  unsupported_arguments.cpp
  "does not satisfy scrydantic::ToolArguments: UnsupportedArguments::value: char is a character type"
)

# Reflected tool declarations: each rejection names the function, member, or
# namespace at fault and the reason.
scry_add_compile_fail_test(
  toolbox-without-tools
  toolbox_without_tools.cpp
  "Lamp does not satisfy scrydantic::Toolbox: Lamp declares no function annotated with scrydantic::tool"
)
scry_add_compile_fail_test(
  tool-on-non-function
  tool_on_non_function.cpp
  "scry::ToolRegistry::add<^^lamp_tools>(): lamp_tools::brightness carries scrydantic::tool, which applies to functions"
)
scry_add_compile_fail_test(
  borrowed-toolbox
  borrowed_toolbox.cpp
  "Lamp is passed as an lvalue: ToolRegistry::add(Toolbox&&) takes ownership of a toolbox"
)
# Pre-bound tools hold move-only handlers: an lvalue is refused by name, not by a
# failed copy deep in the standard library.
scry_add_compile_fail_test(
  borrowed-bound-tools
  borrowed_bound_tools.cpp
  "ToolRegistry::add takes ownership of pre-bound Scrydantic tools (a BoundTool, a std::vector of them, or a ToolSet), whose handlers are move-only, so std::move them in"
)
scry_add_compile_fail_test(
  borrowed-bound-tool
  borrowed_bound_tool.cpp
  "ToolRegistry::add takes ownership of pre-bound Scrydantic tools"
)
scry_add_compile_fail_test(
  borrowed-tool-set
  borrowed_tool_set.cpp
  "ToolRegistry::add takes ownership of pre-bound Scrydantic tools"
)
# Typed answers are tool inputs, so an answer type is held to ToolArguments.
scry_add_compile_fail_test(
  scalar-answer
  scalar_answer.cpp
  "int does not satisfy scrydantic::ToolArguments: int is not a plain aggregate"
)
