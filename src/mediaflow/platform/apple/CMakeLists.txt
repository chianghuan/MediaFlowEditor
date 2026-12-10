# Apple 平台共享后端（macOS / iOS 复用：VideoToolbox 硬解，后续可扩展 Metal / AudioUnit）。
# 仅本目录允许包含 VideoToolbox / CoreMedia / CoreVideo 头文件。

add_library(mediaflow_platform_apple STATIC
  videotoolbox_decoder.cpp
  imageio_image_decoder.cpp
  imageio_image_encoder.cpp
  apple_backends.cpp
)

add_library(mediaflow::platform_apple ALIAS mediaflow_platform_apple)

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
)
mediaflow_set_project_options(mediaflow_platform_apple)
