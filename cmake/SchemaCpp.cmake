# Prefer a compatible installed package or targets supplied by a parent project.
# The fallback is pinned so a fresh checkout builds reproducibly.
# To work on both libraries at once, set FETCHCONTENT_SOURCE_DIR_SCHEMACPP to your
# schemacpp checkout. New codec, schema, or binding behavior belongs there, not
# worked around here.
set(HARNESSCPP_SCHEMACPP_MIN_VERSION 0.10.0)
option(HARNESSCPP_FETCH_SCHEMACPP "Fetch schemacpp when no package is available" ON)

if(NOT TARGET schemacpp::schemacpp)
  find_package(schemacpp ${HARNESSCPP_SCHEMACPP_MIN_VERSION} CONFIG QUIET)
endif()

if(NOT TARGET schemacpp::schemacpp)
  if(NOT HARNESSCPP_FETCH_SCHEMACPP)
    message(
      FATAL_ERROR
      "schemacpp ${HARNESSCPP_SCHEMACPP_MIN_VERSION} is required. Set CMAKE_PREFIX_PATH or schemacpp_DIR to its installation, or enable HARNESSCPP_FETCH_SCHEMACPP."
    )
  endif()

  block()
    # Dependency tests and examples belong to schemacpp's own repository.
    set(SCHEMACPP_BUILD_TESTS OFF)
    set(SCHEMACPP_BUILD_EXAMPLES OFF)
    set(SCHEMACPP_SANITIZER ${HARNESSCPP_SANITIZER})
    FetchContent_Declare(
      schemacpp
      GIT_REPOSITORY https://github.com/crybo-rybo/schemacpp.git
      GIT_TAG 597b887f0fbeaec7e27cf4af9015002807fcdd0e # v0.10.0
      SYSTEM
    )
    FetchContent_MakeAvailable(schemacpp)
  endblock()
endif()

if(NOT TARGET schemacpp::json)
  message(FATAL_ERROR "schemacpp must provide schemacpp::schemacpp and schemacpp::json")
endif()
