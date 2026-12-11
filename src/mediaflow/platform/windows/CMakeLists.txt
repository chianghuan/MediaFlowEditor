# Windows 平台后端实现（Win32 窗口/Surface + 显示器色彩管理 + WASAPI 音频 + WIC 图片）。
# 仅本目录允许包含 <windows.h> / WASAPI / COM / DXGI / Win32-Vulkan Surface 头文件。

add_library(mediaflow_platform_windows STATIC
  wasapi_audio_output.cpp
  wic_image_decoder.cpp
  wic_image_encoder.cpp
  win32_display_color.cpp
  win32_window.cpp
  win32_surface.cpp
  windows_backends.cpp
)

add_library(mediaflow::platform_windows ALIAS mediaflow_platform_windows)

target_include_directories(mediaflow_platform_windows PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mediaflow_platform_windows
  PUBLIC mediaflow::platform_common mediaflow::editor
  PRIVATE user32 gdi32 ole32 windowscodecs dxgi)
target_compile_definitions(mediaflow_platform_windows PRIVATE
  UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00)

if(MEDIAFLOW_VULKAN_FOUND)
  find_package(Vulkan REQUIRED)
  target_link_libraries(mediaflow_platform_windows
    PUBLIC mediaflow::platform_vulkan
    PRIVATE Vulkan::Vulkan)
  target_include_directories(mediaflow_platform_windows SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
  target_compile_definitions(mediaflow_platform_windows PUBLIC MEDIAFLOW_HAS_VULKAN=1)
endif()

mediaflow_set_project_options(mediaflow_platform_windows)
