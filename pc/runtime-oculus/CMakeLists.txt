# Oculus games on RinCast: games written for Meta's Oculus PC SDK (LibOVR) run on
# whichever OpenXR runtime is active, RinCast XR or SteamVR.
#
# Output layout (bin/<config>/oculus):
#   RiftLiftOpenXR64.dll        the Oculus bridge: the Oculus PC SDK's API on OpenXR. Built
#                               unchanged from RiftLift (deps/riftlift, MIT, derived from Revive).
#   rincast-oculus-launch.exe   starts a game with the bridge loaded into it
#   LICENSE.txt                 the bridge's license
#
# scripts/fetch-deps.ps1 -Xr downloads RiftLift, the Oculus PC SDK headers, Detours and the
# OpenXR SDK into deps/ (RC_DEPS). The rc-detours target comes from ../runtime-openxr.

set(RL ${RC_DEPS}/riftlift/runtime)
set(XR_OVR ${RC_DEPS}/oculus-sdk/LibOVR)
set(OCULUS_OUT_RELEASE ${CMAKE_BINARY_DIR}/bin/Release/oculus)
set(OCULUS_OUT_DEBUG ${CMAKE_BINARY_DIR}/bin/Debug/oculus)

# The bridge carries its own OpenXR loader, so it doesn't depend on one in the game's folder.
set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${RC_DEPS}/openxr-sdk ${CMAKE_CURRENT_BINARY_DIR}/openxr-sdk EXCLUDE_FROM_ALL)
set_property(TARGET openxr_loader PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

file(GLOB BRIDGE_SOURCES ${RL}/windows-openxr/*.cpp)
add_library(rincast-oculus-bridge SHARED
  ${BRIDGE_SOURCES}
  ${XR_OVR}/Shim/OVR_CAPI_Util.cpp
  ${XR_OVR}/Shim/OVR_StereoProjection.cpp
  ${RL}/Externals/glad/src/glad.c
  ${RL}/windows-openxr/RiftLiftOpenXR.def)
set_target_properties(rincast-oculus-bridge PROPERTIES
  OUTPUT_NAME RiftLiftOpenXR64
  CXX_STANDARD 17
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${OCULUS_OUT_RELEASE}
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${OCULUS_OUT_DEBUG})
target_include_directories(rincast-oculus-bridge PRIVATE
  ${RL}/Externals/microprofile
  ${RL}/Externals/glad/include
  ${RL}/Externals/Vulkan/include
  ${XR_OVR}/Include)
target_compile_definitions(rincast-oculus-bridge PRIVATE
  UNICODE _UNICODE NOMINMAX OVR_DLL_BUILD MICROPROFILE_ENABLED=0 MICROPROFILE_GPU_TIMERS=0
  XR_USE_PLATFORM_WIN32 VK_NO_PROTOTYPES VK_USE_PLATFORM_WIN32_KHR _CRT_SECURE_NO_WARNINGS)
# Not this project's code: its warnings are upstream's to fix.
target_compile_options(rincast-oculus-bridge PRIVATE /W0 /utf-8)
target_link_libraries(rincast-oculus-bridge PRIVATE
  rc-detours openxr_loader ws2_32 opengl32 d3d11 dxgi dxguid dsound winmm shlwapi pathcch)
add_custom_command(TARGET rincast-oculus-bridge POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy ${RL}/LICENSE $<TARGET_FILE_DIR:rincast-oculus-bridge>/LICENSE.txt)

add_executable(rincast-oculus-launch WIN32 launcher.cpp)
set_target_properties(rincast-oculus-launch PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${OCULUS_OUT_RELEASE}
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${OCULUS_OUT_DEBUG})
target_compile_definitions(rincast-oculus-launch PRIVATE UNICODE _UNICODE NOMINMAX)
target_link_libraries(rincast-oculus-launch PRIVATE rc-detours shell32)
add_dependencies(rincast-oculus-launch rincast-oculus-bridge)
