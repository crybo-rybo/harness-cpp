#pragma once

// Reflection-free C++23 boundary guard.
//
// Files that parse untrusted bytes (error.cpp, http.cpp, json_text.cpp, sse.cpp)
// include this header first and are compiled as C++23 without -freflection so
// clang-tidy can analyze them. They may include only the standard library, libcurl,
// other reflection-free src/ headers, <harnesscpp/config.hpp>, <harnesscpp/error.hpp>,
// <schemacpp/error.hpp>, and <schemacpp/json.hpp>. scripts/lint.sh enforces this.

#if defined(__cpp_impl_reflection)
#error "reflection-free C++23 sources must be compiled without -freflection"
#endif
