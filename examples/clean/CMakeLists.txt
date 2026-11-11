# The paper's short programs on the current API: one executable per `c_*.cpp`, the harness headers
# beside them, linked like the full examples. Their tests join the protocols test binary
# (examples/protocols/CMakeLists.txt), so the three test binaries stay three.
file(
  GLOB CLEAN_EXAMPLES
  LIST_DIRECTORIES false
  c_*.cpp)
foreach(EXAMPLE ${CLEAN_EXAMPLES})
  get_filename_component(EXAMPLE_NAME ${EXAMPLE} NAME_WE)
  add_executable(${EXAMPLE_NAME} ${EXAMPLE})
  target_include_directories(${EXAMPLE_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${EXAMPLE_NAME} ${PROJECT_NAME} ${PROJECT_NAME}_protocols)
endforeach(EXAMPLE)
