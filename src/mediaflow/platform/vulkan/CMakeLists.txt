# 跨平台 Vulkan GPU 渲染后端（Windows / Linux / Android / 鸿蒙共用；Apple 继续使用 Metal）。
# 约束：本目录源码禁止包含任何 OS SDK 头文件（无 <windows.h> / X11 / Android 依赖）。

find_package(Vulkan QUIET)
find_program(MEDIAFLOW_GLSLANG_VALIDATOR NAMES glslangValidator)

if(NOT Vulkan_FOUND)
  message(STATUS "Vulkan SDK 未找到，跳过 mediaflow_platform_vulkan 目标（回落 CPU 渲染）。")
  return()
endif()

if(NOT MEDIAFLOW_GLSLANG_VALIDATOR)
  message(STATUS "glslangValidator 未找到，跳过 mediaflow_platform_vulkan 目标（回落 CPU 渲染）。")
  return()
endif()

set(MEDIAFLOW_VULKAN_FOUND TRUE PARENT_SCOPE)

set(VULKAN_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${VULKAN_SHADER_OUT_DIR}")

function(mediaflow_compile_vulkan_shader INPUT_FILE VAR_NAME OUT_HEADER)
  set(IN_PATH "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${INPUT_FILE}")
  set(OUT_PATH "${VULKAN_SHADER_OUT_DIR}/${OUT_HEADER}")
  add_custom_command(
    OUTPUT "${OUT_PATH}"
    COMMAND "${MEDIAFLOW_GLSLANG_VALIDATOR}" -V --vn "${VAR_NAME}" -o "${OUT_PATH}" "${IN_PATH}"
    DEPENDS "${IN_PATH}"
    COMMENT "Compiling Vulkan GLSL shader ${INPUT_FILE} -> ${OUT_HEADER}"
    VERBATIM
  )
  set(GENERATED_SHADER_HEADERS ${GENERATED_SHADER_HEADERS} "${OUT_PATH}" PARENT_SCOPE)
endfunction()

set(GENERATED_SHADER_HEADERS "")
mediaflow_compile_vulkan_shader(color_convert.vert          kSpvColorConvertVert      color_convert_vert_spv.hpp)
mediaflow_compile_vulkan_shader(color_convert_nv12.frag     kSpvColorConvertNv12Frag  color_convert_nv12_frag_spv.hpp)
mediaflow_compile_vulkan_shader(color_convert_yuv420p.frag  kSpvColorConvertYuvFrag   color_convert_yuv420p_frag_spv.hpp)
mediaflow_compile_vulkan_shader(color_convert_rgb.frag      kSpvColorConvertRgbFrag   color_convert_rgb_frag_spv.hpp)
mediaflow_compile_vulkan_shader(compose.vert                kSpvComposeVert           compose_vert_spv.hpp)
mediaflow_compile_vulkan_shader(compose.frag                kSpvComposeFrag           compose_frag_spv.hpp)
mediaflow_compile_vulkan_shader(present.vert                kSpvPresentVert           present_vert_spv.hpp)
mediaflow_compile_vulkan_shader(present.frag                kSpvPresentFrag           present_frag_spv.hpp)

add_library(mediaflow_platform_vulkan STATIC
  vulkan_gpu_context.cpp
  vulkan_renderer.cpp
  vulkan_color_convert_renderer.cpp
  vulkan_compositor_renderer.cpp
  vulkan_swapchain.cpp
  ${GENERATED_SHADER_HEADERS}
)

add_library(mediaflow::platform_vulkan ALIAS mediaflow_platform_vulkan)

target_include_directories(mediaflow_platform_vulkan
  PUBLIC  ${PROJECT_SOURCE_DIR}/src
  PRIVATE "${VULKAN_SHADER_OUT_DIR}"
)
target_include_directories(mediaflow_platform_vulkan SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
target_link_libraries(mediaflow_platform_vulkan
  PUBLIC  mediaflow::core mediaflow::hal
  PRIVATE Vulkan::Vulkan
)
mediaflow_set_project_options(mediaflow_platform_vulkan)
