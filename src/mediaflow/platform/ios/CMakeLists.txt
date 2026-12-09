# iOS 平台后端预留目录（VideoToolbox / Metal / AudioUnit）。

add_library(mediaflow_platform_ios INTERFACE)
add_library(mediaflow::platform_ios ALIAS mediaflow_platform_ios)
target_link_libraries(mediaflow_platform_ios INTERFACE mediaflow::platform_common)
