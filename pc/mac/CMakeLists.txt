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

file(READ "${RC_ROOT}/VERSION" RINCAST_VERSION)
string(STRIP "${RINCAST_VERSION}" RINCAST_VERSION)
set(RC_UI ${CMAKE_CURRENT_LIST_DIR}/ui)
configure_file("${RC_UI}/Info.plist" "${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist" @ONLY)

# Everything the CLI streamer and RinCast.app share. The two front ends differ:
# main_terminal.cpp for scripts/CI, pc/mac/ui with the shared web UI for the .app bundle.
set(RINCAST_STREAMER_CORE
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
  ${RC_POSIX}/util_posix.cpp
  ${RC_POSIX}/http_curl.cpp
  ${RC_POSIX}/system_posix.cpp
  ${RC_POSIX}/audio_devices_none.cpp
  ${RC_SRC}/vr/axrb/axrb_wire.cpp
  ${RC_SRC}/vr/axrb/axrb_session.cpp
  ${RC_SRC}/vr/axrb/axrb_tracking.cpp
  ${RC_SRC}/vr/axrb/axrb_server.cpp
  ${RC_MAC}/axrb_surfaces_mac.mm
  ${RC_MAC}/metal_compositor.mm
  ${RC_MAC}/vr_stream_mac.mm
  ${RC_MAC}/util_mac.mm
  ${RC_MAC}/gpu_mac.mm
  ${RC_MAC}/monitors_mac.mm
  ${RC_MAC}/desktop_stream_mac.mm
  ${RC_MAC}/vt_encoder.mm
  ${RC_MAC}/input_mac.mm
  ${RC_MAC}/audio_mac.mm
)

set(RINCAST_MAC_FRAMEWORKS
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

add_executable(rincast-streamer ${RINCAST_STREAMER_CORE} ${RC_POSIX}/main_terminal.cpp)
target_include_directories(rincast-streamer PRIVATE
  ${RC_SRC} ${RC_ROOT}/pc/common ${RC_TP} ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(rincast-streamer PRIVATE RINCAST_HAVE_CURL=1 RINCAST_AXRB_BRIDGE=1)
target_compile_options(rincast-streamer PRIVATE
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
  -Wall -Wno-unused-parameter
)
target_link_libraries(rincast-streamer PRIVATE
  rincast-core Threads::Threads CURL::libcurl ${RINCAST_MAC_FRAMEWORKS})

option(RINCAST_MAC_APP "Build RinCast.app (window + menu bar item)" ON)
if(RINCAST_MAC_APP)
  set(RC_APP_ICON ${RC_UI}/RinCast.icns)
  set(RC_APP_ICON_PNG ${RC_UI}/AppIcon-512.png)
  set(RC_MENU_ICON ${RC_UI}/MenuBarIcon.png)
  set(RC_MENU_ICON2 ${RC_UI}/MenuBarIcon@2x.png)
  set_source_files_properties(
    ${RC_APP_ICON} ${RC_APP_ICON_PNG} ${RC_MENU_ICON} ${RC_MENU_ICON2}
    PROPERTIES MACOSX_PACKAGE_LOCATION Resources)

  # The window's web UI: the files Windows and Linux put next to the executable, as they are, in
  # Contents/Resources/ui. A changed file is copied again without relinking the app.
  set(RC_WEB_UI ${RC_ROOT}/pc/streamer/ui)
  set(RC_WEB_BRIDGE ${RC_UI}/webview-bridge.js)
  set_source_files_properties(${RC_WEB_BRIDGE} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
  file(GLOB_RECURSE RC_WEB_FILES CONFIGURE_DEPENDS ${RC_WEB_UI}/*)
  foreach(file IN LISTS RC_WEB_FILES)
    file(RELATIVE_PATH folder ${RC_WEB_UI} ${file})
    get_filename_component(folder "${folder}" DIRECTORY)
    string(REGEX REPLACE "/$" "" place "Resources/ui/${folder}")
    set_source_files_properties(${file} PROPERTIES MACOSX_PACKAGE_LOCATION "${place}")
  endforeach()

  add_executable(RinCast MACOSX_BUNDLE
    ${RINCAST_STREAMER_CORE}
    ${RC_UI}/main_mac.mm
    ${RC_UI}/RCMacApp.mm
    ${RC_UI}/RCWebUi.mm
    ${RC_WEB_BRIDGE} ${RC_WEB_FILES}
    ${RC_APP_ICON} ${RC_APP_ICON_PNG} ${RC_MENU_ICON} ${RC_MENU_ICON2})
  target_include_directories(RinCast PRIVATE
    ${RC_SRC} ${RC_ROOT}/pc/common ${RC_TP} ${CMAKE_CURRENT_BINARY_DIR}/generated ${RC_UI})
  target_compile_definitions(RinCast PRIVATE RINCAST_HAVE_CURL=1 RINCAST_AXRB_BRIDGE=1)
  target_compile_options(RinCast PRIVATE
    $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
    -Wall -Wno-unused-parameter)
  target_link_libraries(RinCast PRIVATE
    rincast-core Threads::Threads CURL::libcurl ${RINCAST_MAC_FRAMEWORKS} "-framework WebKit")
  set_target_properties(RinCast PROPERTIES
    OUTPUT_NAME RinCast
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist"
    MACOSX_BUNDLE_BUNDLE_NAME RinCast
    MACOSX_BUNDLE_GUI_IDENTIFIER app.rincast.streamer
    MACOSX_BUNDLE_ICON_FILE RinCast
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${RINCAST_VERSION}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${RINCAST_VERSION}"
    MACOSX_BUNDLE_COPYRIGHT "MIT License")
  add_dependencies(RinCast rincast-streamer)
endif()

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
