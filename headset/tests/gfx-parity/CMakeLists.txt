# gfx-parity: the headset app's own renderers (menus, panels, the sky, hands, the video shaders)
# run on OpenGL ES and on Vulkan, and their pictures compared. For a Linux PC with Mesa (its
# software renderers will do); see main.cpp for how to run it.
cmake_minimum_required(VERSION 3.22)
project(rincast-gfx-parity CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(RC_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)
set(RC_APP ${RC_ROOT}/headset/app/src/main/cpp)
add_subdirectory(${RC_ROOT}/shared ${CMAKE_CURRENT_BINARY_DIR}/rincast-core)
include(${RC_APP}/gfx/vk/glslang.cmake)

add_executable(gfx-parity
  main.cpp
  ${RC_APP}/gfx/gl.cpp
  ${RC_APP}/gfx/hand_renderer.cpp
  ${RC_APP}/gfx/scene.cpp
  ${RC_APP}/gfx/sky.cpp
  ${RC_APP}/gfx/ui_renderer.cpp
  ${RC_APP}/gfx/vk/vkgl.cpp
  ${RC_APP}/gfx/vk/vk_shader.cpp
  ${RC_APP}/platform/linux/assets_linux.cpp
  ${RC_APP}/stb_impl.cpp
)
target_include_directories(gfx-parity PRIVATE ${RC_APP} ${RC_ROOT}/third_party ${RC_ROOT}/third_party/openxr)
target_compile_definitions(gfx-parity PRIVATE EGL_NO_X11 MESA_EGL_NO_X11_HEADERS RC_APP_SOURCES="${RC_APP}")
target_compile_options(gfx-parity PRIVATE -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fno-strict-aliasing)
target_link_libraries(gfx-parity PRIVATE rincast-core ${RC_GLSLANG_LIBRARIES} EGL GLESv2 vulkan dl pthread)

add_custom_command(TARGET gfx-parity POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${RC_ROOT}/headset/app/src/main/assets/ui $<TARGET_FILE_DIR:gfx-parity>/assets/ui
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${RC_ROOT}/headset/app/src/main/assets/keyboard $<TARGET_FILE_DIR:gfx-parity>/assets/keyboard)
