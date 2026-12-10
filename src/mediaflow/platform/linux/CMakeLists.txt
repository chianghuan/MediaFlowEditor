# Linux 平台后端预留目录（无头 CLI / VA-API / NVDEC-NVENC / Vulkan / PipeWire-ALSA）。

add_library(mediaflow_platform_linux INTERFACE)
add_library(mediaflow::platform_linux ALIAS mediaflow_platform_linux)
target_link_libraries(mediaflow_platform_linux INTERFACE mediaflow::platform_common)
