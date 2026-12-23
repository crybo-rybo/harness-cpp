# Prefer a compatible installed package or targets supplied by a parent project.
# The fallback is pinned so a fresh checkout builds reproducibly.
# To work on both libraries at once, set FETCHCONTENT_SOURCE_DIR_SCHEMA-CPP to your
# schema-cpp checkout. New codec, schema, or binding behavior belongs there, not
# worked around here.
set(HARNESSCPP_SCHEMACPP_MIN_VERSION 0.12.0)
option(HARNESSCPP_FETCH_SCHEMACPP "Fetch schema-cpp when no package is available" ON)

# Releases before 0.12 define only the schemacpp:: names. Fetching beside one would
# define its targets twice, so say what is wrong instead.
if(TARGET schemacpp::schemacpp AND NOT TARGET schema-cpp::schema-cpp)
  message(
    FATAL_ERROR
    "The parent project supplies a schemacpp older than ${HARNESSCPP_SCHEMACPP_MIN_VERSION}. harness-cpp needs schema-cpp ${HARNESSCPP_SCHEMACPP_MIN_VERSION}, which defines schema-cpp::schema-cpp."
  )
endif()

if(NOT TARGET schema-cpp::schema-cpp)
  find_package(schema-cpp ${HARNESSCPP_SCHEMACPP_MIN_VERSION} CONFIG QUIET)
endif()

if(NOT TARGET schema-cpp::schema-cpp)
  if(NOT HARNESSCPP_FETCH_SCHEMACPP)
    message(
      FATAL_ERROR
      "schema-cpp ${HARNESSCPP_SCHEMACPP_MIN_VERSION} is required. Set CMAKE_PREFIX_PATH or schema-cpp_DIR to its installation, or enable HARNESSCPP_FETCH_SCHEMACPP."
    )
  endif()

  block()
    # Dependency tests and examples belong to schema-cpp's own repository.
    set(SCHEMACPP_BUILD_TESTS OFF)
    set(SCHEMACPP_BUILD_EXAMPLES OFF)
    set(SCHEMACPP_SANITIZER ${HARNESSCPP_SANITIZER})
    FetchContent_Declare(
      schema-cpp
      GIT_REPOSITORY https://github.com/crybo-rybo/schema-cpp.git
      GIT_TAG 9d921acdeb00cc2768d537d433d0bae8a8bd298e # v0.12.0
      SYSTEM
    )
    FetchContent_MakeAvailable(schema-cpp)
  endblock()
endif()

if(NOT TARGET schema-cpp::json)
  message(FATAL_ERROR "schema-cpp must provide schema-cpp::schema-cpp and schema-cpp::json")
endif()
