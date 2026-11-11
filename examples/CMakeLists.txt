# The example backends first: the protocols' shared headers register them.
add_subdirectory(backends)
# The protocol cores and the shared headers next: every example links them.
add_subdirectory(protocols)
# The paper's short programs on the current API.
add_subdirectory(clean)

# One binary per top-level example. Not recursive: protocols/ holds headers and tests, backends/ the
# example backends, not examples.
file(GLOB EXAMPLES "*.cpp")
foreach(EXAMPLE ${EXAMPLES})
  get_filename_component(EXAMPLE_NAME ${EXAMPLE} NAME_WLE)
  add_executable(${EXAMPLE_NAME} ${EXAMPLE})
  target_link_libraries(${EXAMPLE_NAME} ${PROJECT_NAME} ${PROJECT_NAME}_protocols)
endforeach(EXAMPLE)
