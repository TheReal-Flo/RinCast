# RinCast XR — OpenXR runtime based on VDXR (MIT, see LICENSE.vdxr) plus the RinCast
# LibOVR backend (based on OVRNull, MIT).
#
# Meta's LibOVR headers and Microsoft GameInput can't be kept in this repository:
# scripts/fetch-deps.ps1 -Xr downloads them, and Detours, into deps/ (RC_DEPS).
#
# Output layout (bin/<config>/openxr):
#   rincast-openxr.dll      OpenXR runtime (VDXR front-end)
#   rincast-openxr.json     runtime manifest registered with the OpenXR loader
#   rincast-ovr64_1.dll     RinCast backend loaded by the runtime (LOAD_LOCAL_LIBOVR)

set(XR_EXT ${CMAKE_CURRENT_LIST_DIR}/external)
set(XR_OUT_RELEASE ${CMAKE_BINARY_DIR}/bin/Release/openxr)
set(XR_OUT_DEBUG ${CMAKE_BINARY_DIR}/bin/Debug/openxr)

set(XR_OVR ${RC_DEPS}/oculus-sdk/LibOVR)
set(XR_GAMEINPUT ${RC_DEPS}/gameinput/native)

get_filename_component(_kits "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
find_program(FXC fxc HINTS "${_kits}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64" REQUIRED)

# Microsoft Detours, built from its source. Its headers are found as <detours.h> and
# as <detours/detours.h>.
set(_detours detours modules disasm image creatwth disolx86 disolx64 disolia64 disolarm disolarm64)
list(TRANSFORM _detours PREPEND ${RC_DEPS}/detours/src/)
list(TRANSFORM _detours APPEND .cpp)
add_library(rc-detours STATIC ${_detours})
foreach(_h detours.h detver.h)
  configure_file(${RC_DEPS}/detours/src/${_h} ${CMAKE_CURRENT_BINARY_DIR}/include/detours/${_h} COPYONLY)
endforeach()
target_include_directories(rc-detours PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/include ${CMAKE_CURRENT_BINARY_DIR}/include/detours)
# Detours jumps over initializations, which only the permissive mode accepts.
target_compile_options(rc-detours PRIVATE /W3 /wd4163 /permissive)

# Meta's loader shim with the runtime's changes (cmake/patch_ovr_shim.cmake).
set(XR_SHIM ${CMAKE_CURRENT_BINARY_DIR}/generated/OVR_CAPIShim.c)
add_custom_command(
  OUTPUT ${XR_SHIM}
  COMMAND ${CMAKE_COMMAND} -DIN=${XR_OVR}/Shim/OVR_CAPIShim.c -DOUT=${XR_SHIM}
          -P ${CMAKE_CURRENT_LIST_DIR}/cmake/patch_ovr_shim.cmake
  DEPENDS ${XR_OVR}/Shim/OVR_CAPIShim.c ${CMAKE_CURRENT_LIST_DIR}/cmake/patch_ovr_shim.cmake
  COMMENT "LibOVR loader shim"
  VERBATIM)

# Compiles an HLSL file into a header with a byte array named <prefix><name>.
function(rc_compile_shader out_var src profile prefix defines)
  get_filename_component(name ${src} NAME_WE)
  set(header ${CMAKE_CURRENT_BINARY_DIR}/shaders/${name}.h)
  set(def_args)
  foreach(d ${defines})
    list(APPEND def_args /D ${d})
  endforeach()
  add_custom_command(
    OUTPUT ${header}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders
    COMMAND ${FXC} /nologo /O3 /T ${profile} /E main ${def_args}
            /I ${XR_EXT}/FidelityFX-FSR/ffx-fsr /I ${XR_EXT}/FidelityFX-CAS/ffx-cas
            /Vn ${prefix}${name} /Fh ${header} ${src}
    DEPENDS ${src}
    COMMENT "fxc ${name}"
    VERBATIM)
  set(${out_var} ${${out_var}} ${header} PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# rincast-ovr64_1.dll (RinCast backend, a LibOVR runtime under its own name)
# ---------------------------------------------------------------------------
set(BACKEND_SHADERS)
rc_compile_shader(BACKEND_SHADERS ${CMAKE_CURRENT_LIST_DIR}/ovr-backend/ReprojectVS.hlsl vs_5_0 k_ "HLSL")
rc_compile_shader(BACKEND_SHADERS ${CMAKE_CURRENT_LIST_DIR}/ovr-backend/ReprojectPS.hlsl ps_5_0 k_ "HLSL")

add_library(rincast-ovr SHARED
  ovr-backend/api.cpp
  ovr-backend/dllmain.cpp
  ovr-backend/driver.cpp
  ovr-backend/log.cpp
  ovr-backend/stubs.cpp
  ${XR_OVR}/Shim/OVR_CAPI_Util.cpp
  ${XR_OVR}/Shim/OVR_StereoProjection.cpp
  ${BACKEND_SHADERS}
)
set_target_properties(rincast-ovr PROPERTIES
  OUTPUT_NAME rincast-ovr64_1
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${XR_OUT_RELEASE}
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${XR_OUT_DEBUG})
target_include_directories(rincast-ovr PRIVATE
  ovr-backend
  ${CMAKE_CURRENT_BINARY_DIR}/shaders
  ${CMAKE_CURRENT_LIST_DIR}/../common
  ${XR_OVR}/Include
  ${XR_OVR}/Include/Extras
  ${XR_EXT}/wil/include)
target_compile_definitions(rincast-ovr PRIVATE OVR_DLL_BUILD _SILENCE_CXX17_CODECVT_HEADER_DEPRECATION_WARNING
  _WINDOWS _USRDLL _CRT_SECURE_NO_WARNINGS)
target_precompile_headers(rincast-ovr PRIVATE ovr-backend/pch.h)
set_source_files_properties(${XR_OVR}/Shim/OVR_CAPI_Util.cpp ${XR_OVR}/Shim/OVR_StereoProjection.cpp
  PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_link_libraries(rincast-ovr PRIVATE RuntimeObject dxgi dxguid d3d11 winmm)
target_compile_options(rincast-ovr PRIVATE /W3 /utf-8 /permissive- /bigobj)

# ---------------------------------------------------------------------------
# rincast-openxr.dll (VDXR front-end)
# ---------------------------------------------------------------------------
set(RUNTIME_SHADERS)
rc_compile_shader(RUNTIME_SHADERS ${CMAKE_CURRENT_LIST_DIR}/runtime/AlphaBlendingCS.hlsl cs_5_0 g_ "")
rc_compile_shader(RUNTIME_SHADERS ${CMAKE_CURRENT_LIST_DIR}/runtime/FullScreenQuadVS.hlsl vs_5_0 g_ "")
rc_compile_shader(RUNTIME_SHADERS ${CMAKE_CURRENT_LIST_DIR}/runtime/ResolveMultisampledDepthPS.hlsl ps_5_0 g_ "")
rc_compile_shader(RUNTIME_SHADERS ${CMAKE_CURRENT_LIST_DIR}/runtime/SharpeningCS.hlsl cs_5_0 g_ "")
rc_compile_shader(RUNTIME_SHADERS ${CMAKE_CURRENT_LIST_DIR}/runtime/UpscalingCS.hlsl cs_5_0 g_ "")

file(GLOB RUNTIME_SOURCES ${CMAKE_CURRENT_LIST_DIR}/runtime/*.cpp ${CMAKE_CURRENT_LIST_DIR}/runtime/framework/*.cpp)
set(RUNTIME_EXTRA_SOURCES
  ${XR_SHIM}
  ${XR_EXT}/cJSON/cJSON.c
  ${XR_OVR}/Shim/OVR_CAPI_Util.cpp
  ${XR_OVR}/Shim/OVR_StereoProjection.cpp
  ${XR_EXT}/openvr/samples/drivers/drivers/handskeletonsimulation/src/hand_simulation.cpp)

add_library(rincast-openxr SHARED
  ${RUNTIME_SOURCES}
  ${RUNTIME_EXTRA_SOURCES}
  ${RUNTIME_SHADERS}
  runtime/rincast-openxr.def
  runtime/resource.rc)
set_target_properties(rincast-openxr PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${XR_OUT_RELEASE}
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${XR_OUT_DEBUG})
target_include_directories(rincast-openxr PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}/shaders
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  runtime
  ${XR_EXT}/OpenXR-SDK/include
  ${XR_EXT}/OpenXR-SDK/src/common
  ${XR_EXT}/xrutil
  ${XR_EXT}/xrutil/XrUtility
  ${XR_OVR}/Include
  ${XR_OVR}/Include/Extras
  ${XR_OVR}/Shim
  ${XR_EXT}/Vulkan-SDK/include
  ${XR_EXT}/OpenGL
  ${XR_EXT}/fmt/include
  ${XR_EXT}/openvr/samples/drivers/drivers/handskeletonsimulation/src
  ${XR_EXT}/openvr/headers
  ${XR_EXT}/openvr/samples/drivers/utils/vrmath
  ${XR_EXT}/FidelityFX-FSR/ffx-fsr
  ${XR_EXT}/FidelityFX-CAS/ffx-cas
  ${XR_EXT}/cJSON
  ${XR_EXT}/wil/include
  ${XR_GAMEINPUT}/include)
target_compile_definitions(rincast-openxr PRIVATE
  RUNTIME_NAMESPACE=rincast_openxr STANDALONE_RUNTIME LOAD_LOCAL_LIBOVR UNICODE _UNICODE
  _WINDOWS _USRDLL _CRT_SECURE_NO_WARNINGS)
target_precompile_headers(rincast-openxr PRIVATE runtime/pch.h)
set_source_files_properties(${RUNTIME_EXTRA_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_link_directories(rincast-openxr PRIVATE ${XR_EXT}/Vulkan-SDK/lib ${XR_GAMEINPUT}/lib/x64)
target_link_libraries(rincast-openxr PRIVATE dxgi dxguid d3d11 d3d12 vulkan-1 opengl32 ntdll rc-detours GameInput)
target_compile_options(rincast-openxr PRIVATE /W3 /utf-8 /bigobj /Zc:__cplusplus)
set_property(TARGET rincast-openxr PROPERTY CXX_STANDARD 17)

# commit.h is normally generated by the VDXR pre-build step.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/commit.h "const char* RuntimeCommitHash = \"rincast\";\n")

add_custom_command(TARGET rincast-openxr POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_LIST_DIR}/runtime/rincast-openxr.json $<TARGET_FILE_DIR:rincast-openxr>/rincast-openxr.json)
add_dependencies(rincast-openxr rincast-ovr)
