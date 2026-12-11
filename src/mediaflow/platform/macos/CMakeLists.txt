# macOS 平台后端实现（AppKit 窗口/Surface + CoreAudio/AudioQueue 音频）。
# 仅本目录允许包含 Cocoa / CoreGraphics / AudioToolbox / CoreAudio 头文件。

add_library(mediaflow_platform_macos STATIC
  coreaudio_output.cpp
  cocoa_window.mm
  cocoa_surface.cpp
)

add_library(mediaflow::platform_macos ALIAS mediaflow_platform_macos)

set_target_properties(mediaflow_platform_macos PROPERTIES
  OBJCXX_STANDARD 20
  OBJCXX_STANDARD_REQUIRED ON
  OBJCXX_EXTENSIONS OFF
)

set_source_files_properties(cocoa_window.mm PROPERTIES
  COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(mediaflow_platform_macos PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mediaflow_platform_macos
  PUBLIC mediaflow::platform_common mediaflow::platform_apple mediaflow::editor
  PRIVATE
    "-framework Cocoa"
    "-framework CoreGraphics"
    "-framework QuartzCore"
    "-framework Metal"
    "-framework AudioToolbox"
    "-framework CoreAudio"
)
mediaflow_set_project_options(mediaflow_platform_macos)
