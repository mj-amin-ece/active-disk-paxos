# The protocol cores (the paper's deliverable) and the shared headers of the examples: header-only
# and linked by every example. They are tested on their own, so the library's test binary tests the
# library alone.
add_library(${PROJECT_NAME}_protocols INTERFACE)
target_include_directories(${PROJECT_NAME}_protocols INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${PROJECT_NAME}_protocols INTERFACE ${PROJECT_NAME})
# The example backends the examples register: the io_uring one when built.
if(TARGET ${PROJECT_NAME}_io_uring)
  target_link_libraries(${PROJECT_NAME}_protocols INTERFACE ${PROJECT_NAME}_io_uring)
endif()

# gtest_discover_tests comes from CMake's GoogleTest module; the GTest targets themselves are
# fetched in tests/CMakeLists.txt and resolved at generate time.
include(GoogleTest)
# The tests of the protocol cores, and those of the clean programs under examples/clean/tests (the
# paper's programs on the current API).
file(
  GLOB PROTOCOL_TEST_SOURCES
  LIST_DIRECTORIES false
  tests/*.cpp ${CMAKE_SOURCE_DIR}/examples/clean/tests/*.cpp)
add_executable(${PROJECT_NAME}_protocols_test ${PROTOCOL_TEST_SOURCES})
target_link_libraries(${PROJECT_NAME}_protocols_test PRIVATE GTest::gtest_main
                                                             ${PROJECT_NAME}_protocols)
target_include_directories(
  ${PROJECT_NAME}_protocols_test PRIVATE ${CMAKE_SOURCE_DIR}/tests/support
                                         ${CMAKE_SOURCE_DIR}/examples/clean)
gtest_discover_tests(${PROJECT_NAME}_protocols_test PROPERTIES LABELS protocols)
