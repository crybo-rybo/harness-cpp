# Prefer a compatible installed package or targets supplied by a parent project.
# The fallback is pinned so a fresh checkout builds reproducibly.
# To work on both libraries at once, set FETCHCONTENT_SOURCE_DIR_SCHEMACPP to your
# schemacpp checkout. New codec, schema, or binding behavior belongs there, not
# worked around here.
set(SCRY_SCHEMACPP_MIN_VERSION 0.9.0)
option(SCRY_FETCH_SCHEMACPP "Fetch schemacpp when no package is available" ON)

if(NOT TARGET schemacpp::schemacpp)
  find_package(schemacpp ${SCRY_SCHEMACPP_MIN_VERSION} CONFIG QUIET)
endif()

if(NOT TARGET schemacpp::schemacpp)
  if(NOT SCRY_FETCH_SCHEMACPP)
    message(
      FATAL_ERROR
      "schemacpp ${SCRY_SCHEMACPP_MIN_VERSION} is required. Set CMAKE_PREFIX_PATH or schemacpp_DIR to its installation, or enable SCRY_FETCH_SCHEMACPP."
    )
  endif()

  block()
    # Dependency tests and examples belong to schemacpp's own repository.
    set(SCHEMACPP_BUILD_TESTS OFF)
    set(SCHEMACPP_BUILD_EXAMPLES OFF)
    set(SCHEMACPP_SANITIZER ${SCRY_SANITIZER})
    FetchContent_Declare(
      schemacpp
      GIT_REPOSITORY https://github.com/crybo-rybo/schemacpp.git
      GIT_TAG 1e0565e7c383d71cce6cb5a95c8796e43025a6b7 # v0.9.0
      SYSTEM
    )
    FetchContent_MakeAvailable(schemacpp)
  endblock()
endif()

if(NOT TARGET schemacpp::json)
  message(FATAL_ERROR "schemacpp must provide schemacpp::schemacpp and schemacpp::json")
endif()
