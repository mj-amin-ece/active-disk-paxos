cmake_minimum_required(VERSION 3.24.0)

# see toolchain.cmake for additional compiler settings

project(
  "commpass"
  VERSION 0.1.0
  DESCRIPTION
    "Commpass: Optimal communication framework for distributed algorithms aggregating OS bypass, scheduling backends and system configurations."
  LANGUAGES CXX)

set(CMAKE_DEBUG_POSTFIX "d")

# Emit compile_commands.json for clang-tidy / clangd / IWYU.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Sanitizer toggles. Mutually exclusive: ASan/UBSan can stack, TSan must be alone. The
# CMakePresets.json file wires the common combinations.
option(ENABLE_ASAN "Build with AddressSanitizer + UBSan" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer (only)" OFF)

if(ENABLE_ASAN AND ENABLE_TSAN)
  message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN cannot be combined.")
endif()

if(ENABLE_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
elseif(ENABLE_UBSAN)
  add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=undefined)
endif()

# Use mold if installed; fall back to the system default linker otherwise. Skip when ThreadSanitizer
# is on: old TSan + mold combinations have surprised people. Re-evaluate if you bump mold past 2.x
# and want to drop the carve-out.
find_program(MOLD_LINKER mold)
if(MOLD_LINKER AND NOT ENABLE_TSAN)
  add_link_options(-fuse-ld=mold)
  message(STATUS "Linking with mold: ${MOLD_LINKER}")
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# The system libraries as imported targets with their include directories and flags, not bare names
# the linker resolves. A consumer of the installed package re-finds them through
# commpassConfig.cmake.
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBBPF REQUIRED IMPORTED_TARGET libbpf)
pkg_check_modules(LIBXDP REQUIRED IMPORTED_TARGET libxdp)
pkg_check_modules(LIBIBVERBS REQUIRED IMPORTED_TARGET libibverbs)
pkg_check_modules(LIBCGROUP REQUIRED IMPORTED_TARGET libcgroup)
find_package(fmt REQUIRED)

# CONFIGURE_DEPENDS: a new file re-runs the glob at build time instead of needing a re-configure.
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS "include/*.h")

add_library(${PROJECT_NAME} STATIC ${SOURCES})
add_library(${PROJECT_NAME}::${PROJECT_NAME} ALIAS ${PROJECT_NAME})
set_target_properties(${PROJECT_NAME} PROPERTIES VERSION ${PROJECT_VERSION}
                                                 SOVERSION ${PROJECT_VERSION_MAJOR})
# PUBLIC: the public headers name fmt, verbs, libbpf and libxdp types, so a consumer needs their
# include directories too.
target_link_libraries(${PROJECT_NAME} PUBLIC fmt::fmt PkgConfig::LIBBPF PkgConfig::LIBXDP
                                             PkgConfig::LIBIBVERBS PkgConfig::LIBCGROUP)
target_include_directories(
  ${PROJECT_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}>)
target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_23)

# The programs the library ships are compiled at build time by clang's BPF target and embedded as
# byte arrays (cmake/embed_bytes.cmake). They are the XDP support probe (src/xdp/probe.c), the
# dispatcher (src/xdp/dispatcher.c, with BTF: its slots are the freplace targets) and the AF_XDP
# redirect (src/xdp/socket_redirect.c). At run time clang compiles the kernel-side routines' bodies
# alone; a node without it runs every backend.
find_program(CLANG clang REQUIRED)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
# clang -target bpf does not add the host's multiarch directory itself (the <asm/types.h> of Debian
# and Ubuntu lives there); the run-time compiler passes the same -idirafter.
execute_process(
  COMMAND ${CMAKE_CXX_COMPILER} -print-multiarch
  OUTPUT_VARIABLE BPF_MULTIARCH
  RESULT_VARIABLE BPF_MULTIARCH_RC
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
set(BPF_INCLUDE_FLAGS "")
if(BPF_MULTIARCH_RC EQUAL 0 AND NOT "${BPF_MULTIARCH}" STREQUAL "")
  set(BPF_INCLUDE_FLAGS -idirafter /usr/include/${BPF_MULTIARCH})
endif()

# commpass_embed_bpf(<name> <source> <symbol> FLAGS <clang flag>... [DEPENDS <file>...]): compile
# <source> for the BPF target and embed the object as the constexpr array <symbol> in
# ${GENERATED_DIR}/xdp/<name>_elf.inc. The file is rebuilt when the source, the listed headers or
# the embed script change.
function(commpass_embed_bpf name source symbol)
  cmake_parse_arguments(EMBED "" "" "FLAGS;DEPENDS" ${ARGN})
  add_custom_command(
    OUTPUT ${GENERATED_DIR}/xdp/${name}_elf.inc
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GENERATED_DIR}/xdp
    COMMAND ${CLANG} ${EMBED_FLAGS} ${BPF_INCLUDE_FLAGS} -Wall -Werror -target bpf -c ${source} -o
            ${GENERATED_DIR}/xdp/${name}.o
    COMMAND
      ${CMAKE_COMMAND} -DINPUT=${GENERATED_DIR}/xdp/${name}.o
      -DOUTPUT=${GENERATED_DIR}/xdp/${name}_elf.inc -DSYMBOL=${symbol} -P
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bytes.cmake
    DEPENDS ${source} ${EMBED_DEPENDS} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bytes.cmake
    COMMENT "Compiling the embedded BPF program ${name}"
    VERBATIM)
  target_sources(${PROJECT_NAME} PRIVATE ${GENERATED_DIR}/xdp/${name}_elf.inc)
endfunction()
commpass_embed_bpf(probe ${CMAKE_CURRENT_SOURCE_DIR}/src/xdp/probe.c PROBE_ELF FLAGS -O2 -g0)
commpass_embed_bpf(dispatcher ${CMAKE_CURRENT_SOURCE_DIR}/src/xdp/dispatcher.c DISPATCHER_ELF FLAGS
                   -O2 -g)
commpass_embed_bpf(
  socket_redirect
  ${CMAKE_CURRENT_SOURCE_DIR}/src/xdp/socket_redirect.c
  SOCKET_REDIRECT_ELF
  FLAGS
  -O2
  -g
  -I${CMAKE_CURRENT_SOURCE_DIR}/include
  DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/include/net/header/frame_wire.h)
target_include_directories(${PROJECT_NAME} PRIVATE ${GENERATED_DIR})

install(
  TARGETS ${PROJECT_NAME}
  EXPORT ${PROJECT_NAME}Targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
# Under include/commpass/ so that net/, system/, meta/ do not land in the prefix's include/ root;
# the INSTALL_INTERFACE above makes `#include "commpass.h"` resolve for a consumer as it does
# in-tree.
install(
  DIRECTORY include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
  FILES_MATCHING
  PATTERN "*.h")
install(
  EXPORT ${PROJECT_NAME}Targets
  NAMESPACE ${PROJECT_NAME}::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME})
configure_package_config_file(
  cmake/${PROJECT_NAME}Config.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME})
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake
                                 COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}Config.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME})

# Ubuntu 24.04's g++-13 (13.3.0) misdiagnoses libfmt's float formatter (format_dragon) under -O3 as
# an out-of-bounds memmove in this one TU. Under -Werror that is a build break; upstream GCC 13.4
# does not warn. Depending on the 13.3 point release the same bogus analysis surfaces as
# -Warray-bounds or as -Wstringop-overflow, so both are silenced. Command-line suppression is
# required: a file-scope diagnostic pragma does not reach this middle-end warning. Scoped to the
# broken compiler minor.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.4)
  set_source_files_properties(src/discovery/round.cpp
                              PROPERTIES COMPILE_OPTIONS "-Wno-array-bounds;-Wno-stringop-overflow")
endif()

# Must be called at the top level, before `add_subdirectory(tests)`, so the build dir gets a
# top-level CTestTestfile.cmake that ctest --preset debug picks up.
enable_testing()

add_subdirectory(examples)
add_subdirectory(tests)
