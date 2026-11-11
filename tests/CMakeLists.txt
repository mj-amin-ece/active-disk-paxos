include(FetchContent)
cmake_policy(SET CMP0135 NEW)
FetchContent_Declare(googletest
                     URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip)
set(gtest_force_shared_crt
    ON
    CACHE BOOL "" FORCE)
# The install must not carry Google Test.
set(INSTALL_GTEST
    OFF
    CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

# Two binaries by one criterion: whether a test needs root or a NIC. The first, commpass_test, runs
# on a developer's machine. The second, commpass_privileged_test, runs as root on VM node1 and on
# the first node of each tier (the matrix's `unit tests` cells), and its tests skip without root.
# The protocol cores' tests are a third binary under examples/protocols/. Under each binary's
# directory the tests sit by area: the layer of the file under test, as the directories of include/,
# and facade/ for the tests of Commpass itself. Hence the recursive globs; the area decides nothing
# but the subdirectory (docs/internal/reference/tests.md).
file(
  GLOB_RECURSE UNIT_SOURCES
  LIST_DIRECTORIES false
  unit/*.cpp)
add_executable(${PROJECT_NAME}_test ${UNIT_SOURCES})
target_link_libraries(${PROJECT_NAME}_test PRIVATE GTest::gtest_main ${PROJECT_NAME})
# The io_uring example backend's conformance test, when the backend is built.
if(TARGET ${PROJECT_NAME}_io_uring)
  target_link_libraries(${PROJECT_NAME}_test PRIVATE ${PROJECT_NAME}_io_uring)
endif()
target_include_directories(${PROJECT_NAME}_test PRIVATE ${CMAKE_SOURCE_DIR}/src
                                                        ${CMAKE_CURRENT_SOURCE_DIR}/support)
gtest_discover_tests(${PROJECT_NAME}_test PROPERTIES LABELS unit)

file(
  GLOB_RECURSE PRIVILEGED_SOURCES
  LIST_DIRECTORIES false
  privileged/*.cpp)
add_executable(${PROJECT_NAME}_privileged_test ${PRIVILEGED_SOURCES})
target_link_libraries(${PROJECT_NAME}_privileged_test PRIVATE GTest::gtest_main ${PROJECT_NAME})
target_include_directories(${PROJECT_NAME}_privileged_test
                           PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/support)
gtest_discover_tests(${PROJECT_NAME}_privileged_test PROPERTIES LABELS privileged)

# The `discover` example as a newcomer runs it, without root. Alone on the loopback it describes the
# local system, names the backend and exits 0. With a name no interface has it prints the error's
# code and exits 1 instead of aborting. Each runs through a shell that prints the exit status. The
# expression then pins the last line of the output and the status together: a pass expression alone
# would make ctest ignore the status.
add_test(NAME discover_single_node COMMAND sh -c "$<TARGET_FILE:discover> lo 2>&1; echo exit=$?")
set_tests_properties(discover_single_node PROPERTIES LABELS unit PASS_REGULAR_EXPRESSION
                                                     "Picked backend: UDP\nexit=0\n")
add_test(NAME discover_unknown_interface
         COMMAND sh -c "$<TARGET_FILE:discover> nosuch-if0 2>&1; echo exit=$?")
set_tests_properties(
  discover_unknown_interface
  PROPERTIES LABELS unit PASS_REGULAR_EXPRESSION
             "fatal: no-interface: no interface is named nosuch-if0\nexit=1\n")

# The two-process smoke (abd_ycsb twice on one host over loopback), the smoke script as a test:
# privileged, skipped without root (exit 77).
add_test(NAME two_proc_smoke COMMAND ${CMAKE_SOURCE_DIR}/tools/two_proc_smoke.sh)
set_tests_properties(two_proc_smoke PROPERTIES LABELS privileged SKIP_RETURN_CODE 77 ENVIRONMENT
                                               "BIN=${CMAKE_BINARY_DIR}/examples/abd_ycsb")
# The same smoke over the io_uring example backend, when it is built, on ports of its own. Two tests
# on one host's fixed ports would collide under a parallel ctest.
if(TARGET ${PROJECT_NAME}_io_uring)
  add_test(NAME two_proc_smoke_io_uring COMMAND ${CMAKE_SOURCE_DIR}/tools/two_proc_smoke.sh)
  set_tests_properties(
    two_proc_smoke_io_uring
    PROPERTIES
      LABELS
      privileged
      SKIP_RETURN_CODE
      77
      ENVIRONMENT
      "BIN=${CMAKE_BINARY_DIR}/examples/abd_ycsb;BACKEND=io_uring;MEMBER_PORT=13311;CLIENT_PORT=13312"
  )
endif()

# The out-of-tree consumer: installs this build into a scratch prefix and links it. Only for a build
# without a sanitizer: a plain consumer cannot link an instrumented archive (undefined __asan_*
# symbols), and a sanitizer build is a development artefact, not what one installs.
if(NOT ENABLE_ASAN
   AND NOT ENABLE_TSAN
   AND NOT ENABLE_UBSAN)
  add_test(NAME install_consumer COMMAND ${CMAKE_SOURCE_DIR}/tools/install_consumer.sh)
  set_tests_properties(
    install_consumer PROPERTIES LABELS unit ENVIRONMENT
                                "BUILD_DIR=${CMAKE_BINARY_DIR};SRC_DIR=${CMAKE_SOURCE_DIR}")
endif()
