# Tests of the AXRB bridge (docs/macos-streamer.md). They need no headset, no GPU and no Mac: on
# Windows everything but the socket itself, on Linux and macOS that too.
#
# Part of the PC, Linux and macOS builds with RINCAST_CORE_TESTS=ON, or on its own:
#   cmake -S pc/streamer/tests -B build/axrb-tests && cmake --build build/axrb-tests
#   ctest --test-dir build/axrb-tests
cmake_minimum_required(VERSION 3.22)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(rincast-axrb-tests LANGUAGES C CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  enable_testing()
endif()

set(_root ${CMAKE_CURRENT_LIST_DIR}/../../..)
set(_axrb ${CMAKE_CURRENT_LIST_DIR}/../src/vr/axrb)
if(NOT TARGET rincast-core)
  add_subdirectory(${_root}/shared ${CMAKE_CURRENT_BINARY_DIR}/rincast-core)
endif()
find_package(Threads REQUIRED)

add_executable(rincast-axrb-tests
  axrb_tests.cpp
  bitstream_tests.cpp
  shader_tests.cpp
  ${_axrb}/axrb_wire.cpp
  ${_axrb}/axrb_session.cpp
  ${_axrb}/axrb_tracking.cpp)
if(NOT WIN32)
  target_sources(rincast-axrb-tests PRIVATE axrb_server_tests.cpp ${_axrb}/axrb_server.cpp)
endif()
# metal_shim stands in for Metal's own <metal_stdlib> (shader_tests.cpp).
target_include_directories(rincast-axrb-tests PRIVATE
  ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/metal_shim ${CMAKE_CURRENT_LIST_DIR}/../src ${_root}/pc/common)
target_link_libraries(rincast-axrb-tests PRIVATE rincast-core Threads::Threads)
if(MSVC)
  target_compile_options(rincast-axrb-tests PRIVATE /W3 /utf-8 /permissive-)
  target_compile_definitions(rincast-axrb-tests PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(rincast-axrb-tests PRIVATE -Wall)
endif()
add_test(NAME axrb-bridge COMMAND rincast-axrb-tests)
