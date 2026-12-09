# Android 平台后端预留目录（MediaCodec / Vulkan-GLES / AAudio）。

add_library(mediaflow_platform_android INTERFACE)
add_library(mediaflow::platform_android ALIAS mediaflow_platform_android)
target_link_libraries(mediaflow_platform_android INTERFACE mediaflow::platform_common)
