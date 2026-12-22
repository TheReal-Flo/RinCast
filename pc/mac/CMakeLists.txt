# RinCast Streamer for macOS (pc/mac/README.md). The session layer is the Windows streamer's own
# code, as on Linux; what sits under it comes from pc/streamer/src/platform/mac (ScreenCaptureKit,
# Metal, VideoToolbox, CGEvent input) and platform/posix (what Linux and macOS share). VR comes from
# AXRB, over the bridge in pc/streamer/src/vr/axrb (docs/macos-streamer.md).
#
#   cmake -S pc/mac -B build-mac -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-mac
#
# or with a preset, from this folder: cmake --preset arm64 && cmake --build --preset arm64
cmake_minimum_required(VERSION 3.22)
project(rincast-mac LANGUAGES C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)

set(RC_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(RC_TP ${RC_ROOT}/third_party)
set(RC_SRC ${RC_ROOT}/pc/streamer/src)
set(RC_MAC ${RC_SRC}/platform/mac)
set(RC_POSIX ${RC_SRC}/platform/posix)

if(NOT TARGET rincast-core)
  add_subdirectory(${RC_ROOT}/shared ${CMAKE_BINARY_DIR}/rincast-core)
endif()

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)  # part of the macOS SDK

option(RINCAST_DEV_TOOLS "Build axrb-sim and headset-sim (docs/macos-streamer.md)" ON)

# The compositor's Metal kernel as text in the binary, which compiles it when VR starts: building
# RinCast then takes no Metal toolchain, which only the full Xcode has.
set(_metal_params "${RC_MAC}/vr_composite_params.h")
set(_metal_kernel "${RC_MAC}/vr_composite.metal")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_metal_params}" "${_metal_kernel}")
file(READ "${_metal_params}" RINCAST_METAL_PARAMS)
file(READ "${_metal_kernel}" RINCAST_METAL_KERNEL)
configure_file("${RC_MAC}/vr_composite_metal.h.in" "${CMAKE_CURRENT_BINARY_DIR}/generated/vr_composite_metal.h" @ONLY)

add_executable(rincast-streamer
  # Shared with Windows and Linux
  ${RC_SRC}/app.cpp
  ${RC_SRC}/settings.cpp
  ${RC_SRC}/util_common.cpp
  ${RC_SRC}/session/client_session.cpp
  ${RC_SRC}/net/stream_server.cpp
  ${RC_SRC}/net/port_mapper.cpp
  ${RC_SRC}/stream/video_sender.cpp
  ${RC_SRC}/stream/desktop_stream_common.cpp
  ${RC_SRC}/stream/vr_stream_common.cpp
  ${RC_SRC}/vr/vr_bridge_host.cpp
  ${RC_SRC}/cloud/cloud_client.cpp
  ${RC_SRC}/games/game_library.cpp
  # Linux and macOS
  ${RC_POSIX}/main_terminal.cpp
  ${RC_POSIX}/util_posix.cpp
  ${RC_POSIX}/http_curl.cpp
  ${RC_POSIX}/system_posix.cpp
  ${RC_POSIX}/audio_devices_none.cpp
  # VR from AXRB
  ${RC_SRC}/vr/axrb/axrb_wire.cpp
  ${RC_SRC}/vr/axrb/axrb_session.cpp
  ${RC_SRC}/vr/axrb/axrb_tracking.cpp
  ${RC_SRC}/vr/axrb/axrb_server.cpp
  ${RC_MAC}/axrb_surfaces_mac.mm
  ${RC_MAC}/metal_compositor.mm
  ${RC_MAC}/vr_stream_mac.mm
  # macOS
  ${RC_MAC}/util_mac.mm
  ${RC_MAC}/gpu_mac.mm
  ${RC_MAC}/monitors_mac.mm
  ${RC_MAC}/desktop_stream_mac.mm
  ${RC_MAC}/vt_encoder.mm
  ${RC_MAC}/input_mac.mm
  ${RC_MAC}/audio_mac.mm
)
target_include_directories(rincast-streamer PRIVATE
  ${RC_SRC} ${RC_ROOT}/pc/common ${RC_TP} ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(rincast-streamer PRIVATE RINCAST_HAVE_CURL=1 RINCAST_AXRB_BRIDGE=1)
target_compile_options(rincast-streamer PRIVATE
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
  -Wall -Wno-unused-parameter
)
target_link_libraries(rincast-streamer PRIVATE
  rincast-core
  Threads::Threads
  CURL::libcurl
  "-framework AppKit"
  "-framework ApplicationServices"
  "-framework Carbon"
  "-framework CoreGraphics"
  "-framework CoreMedia"
  "-framework CoreVideo"
  "-framework Foundation"
  "-framework IOKit"
  "-framework IOSurface"
  "-framework Metal"
  "-framework ScreenCaptureKit"
  "-framework VideoToolbox"
)

if(RINCAST_CORE_TESTS)
  add_subdirectory(${RC_ROOT}/pc/streamer/tests ${CMAKE_BINARY_DIR}/axrb-tests)
endif()

if(RINCAST_DEV_TOOLS)
  # Stands in for a headset, as on Windows.
  add_executable(headset-sim ${RC_ROOT}/tools/headset-sim/main.cpp)
  target_link_libraries(headset-sim PRIVATE rincast-core)
  # Stands in for AXRB: renders a room into IOSurfaces and hands them over the bridge.
  add_executable(axrb-sim ${RC_ROOT}/tools/axrb-sim/main.mm ${RC_SRC}/vr/axrb/axrb_wire.cpp)
  target_include_directories(axrb-sim PRIVATE ${RC_SRC} ${RC_ROOT}/pc/common)
  target_compile_options(axrb-sim PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc> -Wall)
  target_link_libraries(axrb-sim PRIVATE
    rincast-core "-framework CoreVideo" "-framework Foundation" "-framework IOSurface" "-framework Metal")
endif()
