#!/usr/bin/env bash

# clang-tidy over the reflection-free C++23 sources (the rest of src/ uses C++26
# reflection, which clang-tidy cannot parse), plus repository include/TODO checks.

set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
clang_tidy="${CLANG_TIDY:-clang-tidy}"
status=0

# Resolve dependency headers through CMake, including installed packages and
# FetchContent overrides. No dependency sources are linted in this repository.
lint_build_dir="${HARNESSCPP_LINT_BUILD_DIR:-build/lint}"
cmake -S . -B "${lint_build_dir}" -G Ninja \
  -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF -DHARNESSCPP_BUILD_EXAMPLES=OFF \
  -DHARNESSCPP_BUILD_TESTING_SUPPORT=OFF
json_includes=()
while IFS= read -r include_dir; do
  if [[ -n "${include_dir}" ]]; then
    json_includes+=(-isystem "${include_dir}")
  fi
done < "${lint_build_dir}/schemacpp-json-includes.txt"

# Discover every reflection-free C++23 source (tracked or untracked) by its
# kernel.hpp guard include.
c23_sources=()
while IFS= read -r file; do
  if [[ -f "${file}" && "${file}" == *.cpp ]] &&
     grep -qE '^#[[:space:]]*include[[:space:]]*"kernel\.hpp"' "${file}"; then
    c23_sources+=("${file}")
  fi
done < <(git ls-files --cached --others --exclude-standard -- 'src/*.cpp')

if [[ ${#c23_sources[@]} -eq 0 ]]; then
  echo "error: no C++23 reflection-free sources found to lint" >&2
  exit 1
fi

"${clang_tidy}" --quiet "${c23_sources[@]}" -- -std=c++23 -Iinclude -Isrc \
  "${json_includes[@]}" || status=1

# Reflection-free C++23 sources and their headers may include only the standard
# library, libcurl, other C++23 src/ headers, <harnesscpp/(config|error).hpp>,
# and <schemacpp/(error|json).hpp>.
c23_headers=()
for file in "${c23_sources[@]}"; do
  header="${file%.cpp}.hpp"
  if [[ -f "${header}" ]]; then
    c23_headers+=("${header}")
  fi
done
if [[ -f src/kernel.hpp ]]; then
  c23_headers+=(src/kernel.hpp)
fi

if grep -nE '#[[:space:]]*include[[:space:]]*[<"](harnesscpp|schemacpp|providers)/|#[[:space:]]*include[[:space:]]*"tool_internal\.hpp"' \
  "${c23_sources[@]}" "${c23_headers[@]}" |
  grep -vE '<harnesscpp/(config|error)\.hpp>' |
  grep -vE '<schemacpp/(error|json)\.hpp>'; then
  echo "error: a reflection-free C++23 file includes a header outside its boundary" >&2
  status=1
fi

if git grep --untracked -nE '//[[:space:]]*TODO([^[:alnum:]_]|$)' -- include src testing examples tests |
  grep -vE 'https?://|#[0-9]+'; then
  echo "error: TODO comments must link an issue" >&2
  status=1
fi

exit "${status}"
