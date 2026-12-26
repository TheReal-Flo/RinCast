# glslang, Khronos' GLSL compiler: on Vulkan the app's shaders, written for OpenGL ES, are compiled
# to SPIR-V with it when the app starts (gfx/vk/vk_shader.h). Downloaded once into deps/ and
# checked against this hash; included by the headset app's builds (Android, Linux) and by
# headset/tests/gfx-parity. Expects RC_ROOT.
set(RC_GLSLANG_VERSION 16.2.0)
set(RC_GLSLANG_URL "https://github.com/KhronosGroup/glslang/archive/refs/tags/${RC_GLSLANG_VERSION}.tar.gz")
set(RC_GLSLANG_SHA256 01985335785c97906a91afe3cb5ee015997696181ec6c125bab5555602ba08e2)
set(RC_GLSLANG_ARCHIVE "${RC_ROOT}/deps/glslang/glslang-${RC_GLSLANG_VERSION}.tar.gz")
if(NOT EXISTS "${RC_GLSLANG_ARCHIVE}")
  message(STATUS "Downloading glslang ${RC_GLSLANG_VERSION}")
  file(DOWNLOAD "${RC_GLSLANG_URL}" "${RC_GLSLANG_ARCHIVE}.part" EXPECTED_HASH SHA256=${RC_GLSLANG_SHA256} TLS_VERIFY ON)
  file(RENAME "${RC_GLSLANG_ARCHIVE}.part" "${RC_GLSLANG_ARCHIVE}")
endif()
file(SHA256 "${RC_GLSLANG_ARCHIVE}" RC_GLSLANG_ACTUAL)
if(NOT RC_GLSLANG_ACTUAL STREQUAL RC_GLSLANG_SHA256)
  message(FATAL_ERROR "${RC_GLSLANG_ARCHIVE} isn't the expected file. Delete it to download it again.")
endif()
set(RC_GLSLANG_DIR "${CMAKE_CURRENT_BINARY_DIR}/glslang-src/glslang-${RC_GLSLANG_VERSION}")
if(NOT EXISTS "${RC_GLSLANG_DIR}/CMakeLists.txt")
  file(ARCHIVE_EXTRACT INPUT "${RC_GLSLANG_ARCHIVE}" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/glslang-src")
endif()

# The compiler alone: no optimizer (which would need SPIRV-Tools; the GPU's driver optimizes what
# it is given), no HLSL, no programs or tests.
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_JS OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(ENABLE_PCH OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# Without debug information: it is a few hundred megabytes of it otherwise, for code nobody here
# steps through.
set(RC_SAVED_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g0 -w")
add_subdirectory("${RC_GLSLANG_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/glslang" EXCLUDE_FROM_ALL)
set(CMAKE_CXX_FLAGS "${RC_SAVED_CXX_FLAGS}")

set(RC_GLSLANG_LIBRARIES glslang glslang-default-resource-limits)
if(TARGET SPIRV)
  list(APPEND RC_GLSLANG_LIBRARIES SPIRV)
endif()
