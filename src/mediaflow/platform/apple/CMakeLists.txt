# Apple 平台共享后端（macOS / iOS 复用：VideoToolbox 硬解、ImageIO 编解码、Metal GPU 渲染）。
# 仅本目录允许包含 VideoToolbox / CoreMedia / CoreVideo / Metal 头文件。

add_library(mediaflow_platform_apple STATIC
  videotoolbox_decoder.cpp
  imageio_image_decoder.cpp
  imageio_image_encoder.cpp
  metal_gpu_context.mm
  metal_renderer.mm
  metal_color_convert_renderer.mm
  metal_compositor_renderer.mm
  apple_backends.cpp
)

add_library(mediaflow::platform_apple ALIAS mediaflow_platform_apple)

set_target_properties(mediaflow_platform_apple PROPERTIES
  OBJCXX_STANDARD 20
  OBJCXX_STANDARD_REQUIRED ON
  OBJCXX_EXTENSIONS OFF
)

set_source_files_properties(
  metal_gpu_context.mm
  metal_renderer.mm
  metal_color_convert_renderer.mm
  metal_compositor_renderer.mm
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(mediaflow_platform_apple PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(mediaflow_platform_apple
  PUBLIC mediaflow::core mediaflow::hal
  PRIVATE
    "-framework VideoToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework CoreFoundation"
    "-framework ImageIO"
    "-framework CoreGraphics"
    "-framework Metal"
    "-framework QuartzCore"
)
mediaflow_set_project_options(mediaflow_platform_apple)
