cmake_minimum_required(VERSION 3.24)
project(commpass_consumer LANGUAGES CXX)
# A program outside the commpass tree: nothing here knows where the sources are.
find_package(commpass CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE commpass::commpass)

# The plug-in proof: the io_uring example backend's sources compiled against the installed package
# and registered by the program. The public headers suffice: nothing of src/ is reachable here.
# Built when liburing is found; tools/install_consumer.sh runs it when it exists.
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBURING IMPORTED_TARGET liburing)
if(LIBURING_FOUND)
  set(EXAMPLE_BACKENDS ${CMAKE_CURRENT_SOURCE_DIR}/../../examples/backends)
  add_executable(plugin plugin.cpp ${EXAMPLE_BACKENDS}/io_uring/backend.cpp)
  target_include_directories(plugin PRIVATE ${EXAMPLE_BACKENDS})
  target_link_libraries(plugin PRIVATE commpass::commpass PkgConfig::LIBURING)
endif()
