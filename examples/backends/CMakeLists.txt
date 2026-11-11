# The example backends: a backend built outside the library, from the installed headers alone,
# registered by the program (docs/internal/internals/adding-a-backend.md). The io_uring backend (UDP
# over a ring, liburing) is built when the package is found. The examples register it through
# examples/protocols/args.h, and tests/install/ compiles the same sources against the installed
# package.
find_package(PkgConfig REQUIRED)
# Re-probe on every configure: pkg_check_modules caches its result, and liburing installed after the
# first configure of a build directory would stay unseen.
unset(__pkg_config_checked_LIBURING CACHE)
pkg_check_modules(LIBURING IMPORTED_TARGET liburing)
# AUTO follows the probe on every configure; ON insists (the configure fails by name without
# liburing); OFF leaves the backend out. A build directory may hold a BOOL-typed cache entry from
# `option()`, OFF when liburing was missing at its first configure. A `set(... CACHE)` never
# overrides a cached value, so such an entry is reset to AUTO here. A `-DCOMMPASS_IO_URING=OFF` of
# the command line is untyped and stays.
get_property(
  _io_uring_cache_type
  CACHE COMMPASS_IO_URING
  PROPERTY TYPE)
if(_io_uring_cache_type STREQUAL "BOOL")
  unset(COMMPASS_IO_URING CACHE)
endif()
set(COMMPASS_IO_URING
    "AUTO"
    CACHE STRING "Build the io_uring example backend: AUTO (when liburing is found), ON or OFF")
set_property(CACHE COMMPASS_IO_URING PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${COMMPASS_IO_URING}" _io_uring_mode)
if(_io_uring_mode STREQUAL "AUTO")
  set(COMMPASS_IO_URING_BUILT ${LIBURING_FOUND})
elseif(_io_uring_mode STREQUAL "ON")
  if(NOT LIBURING_FOUND)
    message(FATAL_ERROR "COMMPASS_IO_URING is ON but liburing was not found (install liburing-dev)")
  endif()
  set(COMMPASS_IO_URING_BUILT ON)
elseif(_io_uring_mode STREQUAL "OFF")
  set(COMMPASS_IO_URING_BUILT OFF)
else()
  # Any other word would read as ON to CMake's if(): refused by name instead.
  message(FATAL_ERROR "COMMPASS_IO_URING is '${COMMPASS_IO_URING}': AUTO, ON or OFF")
endif()

if(COMMPASS_IO_URING_BUILT)
  add_library(${PROJECT_NAME}_io_uring STATIC io_uring/backend.cpp)
  target_include_directories(${PROJECT_NAME}_io_uring PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${PROJECT_NAME}_io_uring PUBLIC ${PROJECT_NAME} PkgConfig::LIBURING)
  target_compile_definitions(${PROJECT_NAME}_io_uring PUBLIC COMMPASS_IO_URING=1)
  message(STATUS "io_uring example backend: on (liburing ${LIBURING_VERSION})")
else()
  message(
    STATUS
      "io_uring example backend: off (liburing not found, or COMMPASS_IO_URING=OFF; AUTO re-probes on the next configure)"
  )
endif()
