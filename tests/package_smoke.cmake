# Exercise the installed harness-cpp and schema-cpp packages without any source includes.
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

set(work_dir "${HARNESSCPP_BINARY_DIR}/package-smoke")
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
run("${CMAKE_COMMAND}" --install "${HARNESSCPP_BINARY_DIR}" --prefix "${prefix}" --config "${CONFIG}")

run(
  "${CMAKE_COMMAND}" -S "${HARNESSCPP_SOURCE_DIR}/tests/package" -B "${work_dir}/consumer"
  -G Ninja -C "${work_dir}/dependency-paths.cmake"
  "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}" ${dependency_dir_flag}
  "-DHARNESSCPP_PACKAGE_PREFIX=${prefix}"
  "-DCMAKE_BUILD_TYPE=${CONFIG}" "-DTESTING_SUPPORT=${TESTING_SUPPORT}"
  "-DSANITIZER=${SANITIZER}"
)
run("${CMAKE_COMMAND}" --build "${work_dir}/consumer")
run("${CMAKE_CTEST_COMMAND}" --test-dir "${work_dir}/consumer" --output-on-failure)

# The consumer above exercises find_dependency in harness-cppConfig. Also build
# the C++23 kernel against the installed JSON target with fetching disabled.
run(
  "${CMAKE_COMMAND}" -S "${HARNESSCPP_SOURCE_DIR}" -B "${work_dir}/installed-dependency"
  -G Ninja -C "${work_dir}/dependency-paths.cmake"
  "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}" ${dependency_dir_flag}
  "-DCMAKE_BUILD_TYPE=${CONFIG}" "-DHARNESSCPP_SANITIZER=${SANITIZER}"
  -DHARNESSCPP_FETCH_SCHEMACPP=OFF -DHARNESSCPP_BUILD_TESTS=OFF -DHARNESSCPP_BUILD_EXAMPLES=OFF
  "-DHARNESSCPP_BUILD_TESTING_SUPPORT=${TESTING_SUPPORT}"
)
run("${CMAKE_COMMAND}" --build "${work_dir}/installed-dependency" --target harnesscpp_c23)
