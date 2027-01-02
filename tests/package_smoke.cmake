# Exercise the installed harness and schema-cpp packages without any source includes.
function(run)
  execute_process(
    COMMAND ${ARGV}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
  )
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "${ARGV}\n${output}\n${error}")
  endif()
endfunction()

set(work_dir "${HARNESS_BINARY_DIR}/package-smoke")
file(REMOVE_RECURSE "${work_dir}")
set(prefix "${work_dir}/stage")
# Use an initial cache file so a list of prefixes remains one CMake value.
file(
  WRITE "${work_dir}/dependency-paths.cmake"
  "set(CMAKE_PREFIX_PATH [==[${prefix};${DEPENDENCY_PREFIX_PATH}]==] CACHE STRING \"\")\n"
)
set(dependency_dir_flag "")
if(DEPENDENCY_DIR)
  set(dependency_dir_flag "-Dschema-cpp_DIR=${DEPENDENCY_DIR}")
endif()
run("${CMAKE_COMMAND}" --install "${HARNESS_BINARY_DIR}" --prefix "${prefix}" --config "${CONFIG}")

file(GLOB_RECURSE test_files "${prefix}/*harness_testing*" "${prefix}/include/harness/testing/*")
if(test_files)
  message(FATAL_ERROR "Test support must not be installed: ${test_files}")
endif()

run(
  "${CMAKE_COMMAND}" -S "${HARNESS_SOURCE_DIR}/tests/package" -B "${work_dir}/consumer"
  -G Ninja -C "${work_dir}/dependency-paths.cmake"
  "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}" ${dependency_dir_flag}
  "-DHARNESS_PACKAGE_PREFIX=${prefix}"
  "-DCMAKE_BUILD_TYPE=${CONFIG}"
  "-DSANITIZER=${SANITIZER}"
)
run("${CMAKE_COMMAND}" --build "${work_dir}/consumer")
run("${CMAKE_CTEST_COMMAND}" --test-dir "${work_dir}/consumer" --output-on-failure)

# The consumer above exercises find_dependency in harnessConfig. Also build
# the C++23 kernel against the installed JSON target with fetching disabled.
run(
  "${CMAKE_COMMAND}" -S "${HARNESS_SOURCE_DIR}" -B "${work_dir}/installed-dependency"
  -G Ninja -C "${work_dir}/dependency-paths.cmake"
  "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}" ${dependency_dir_flag}
  "-DCMAKE_BUILD_TYPE=${CONFIG}" "-DHARNESS_SANITIZER=${SANITIZER}"
  -DHARNESS_FETCH_SCHEMACPP=OFF -DHARNESS_BUILD_TESTS=OFF -DHARNESS_BUILD_EXAMPLES=OFF
)
run("${CMAKE_COMMAND}" --build "${work_dir}/installed-dependency" --target harness_c23)
