# iOS 平台后端目录（复用 mediaflow::platform_apple 的 VideoToolbox 等能力）。

add_library(mediaflow_platform_ios INTERFACE)
add_library(mediaflow::platform_ios ALIAS mediaflow_platform_ios)
target_link_libraries(mediaflow_platform_ios INTERFACE mediaflow::platform_common mediaflow::platform_apple)
