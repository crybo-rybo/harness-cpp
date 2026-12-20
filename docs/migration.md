# Migrating from Scry to harnesscpp

The C++ namespace, include paths and CMake package change together in 0.13.
Rebuild the library and all consumers in a fresh build directory. The new
package does not install compatibility headers or aliases for Scry.

| Before | After |
|---|---|
| `#include <scry/scry.hpp>` | `#include <harnesscpp/harnesscpp.hpp>` |
| `#include <scry/harness.hpp>` | `#include <harnesscpp/harness.hpp>` |
| `scry::Harness`, `scry::Conversation` | `harnesscpp::Harness`, `harnesscpp::Conversation` |
| `find_package(scry 0.12 CONFIG REQUIRED)` | `find_package(harnesscpp 0.13 CONFIG REQUIRED)` |
| `scry::scry`, `scry::testing` | `harnesscpp::harnesscpp`, `harnesscpp::testing` |
| `scry_DIR`, `FETCHCONTENT_SOURCE_DIR_SCRY` | `harnesscpp_DIR`, `FETCHCONTENT_SOURCE_DIR_HARNESSCPP` |
| `SCRY_BUILD_TESTS`, `SCRY_SANITIZER` | `HARNESSCPP_BUILD_TESTS`, `HARNESSCPP_SANITIZER` |
| `SCRY_VERSION`, `SCRY_VERSION_MINOR` | `HARNESSCPP_VERSION`, `HARNESSCPP_VERSION_MINOR` |
| `SCRY_E2E_*`, `SCRY_LINT_BUILD_DIR` | `HARNESSCPP_E2E_*`, `HARNESSCPP_LINT_BUILD_DIR` |

Apply the same prefix change to the other headers, macros, options and example
targets. If using FetchContent, change the declared dependency name and
`FetchContent_MakeAvailable` together. See the [installation example](../README.md#installation)
for the Git URL.

Projects on Scry v0.12.0 also need the [schemacpp migration](schemacpp.md).
For example, `[[= scrydantic::tool{...}]]` becomes `[[= schemacpp::tool{...}]]`.
Projects that already use schemacpp 0.10 can keep those annotations.

The rename leaves version 1 of the conversation document and tool manifest
unchanged. There is no library name to replace in stored JSON. Keep application
tool names stable when resuming an existing conversation.
