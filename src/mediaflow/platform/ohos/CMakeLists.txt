# 鸿蒙（OpenHarmony / HarmonyOS NEXT）平台后端预留目录（AVCodec Kit / Image Kit / OHAudio / Vulkan-GLES）。

add_library(mediaflow_platform_ohos INTERFACE)
add_library(mediaflow::platform_ohos ALIAS mediaflow_platform_ohos)
target_link_libraries(mediaflow_platform_ohos INTERFACE mediaflow::platform_common)
