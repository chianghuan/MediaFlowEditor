# 平台后端层：按目标平台明确分目录组织。
#
# 目录约定：
#   common/   跨平台参考/CPU 实现（零 OS SDK，所有平台可编译与单测）
#   windows/  Windows 平台后端（Win32 窗口、Surface、WASAPI 音频；未来 D3D11/MF）
#   ios/      iOS 平台后端预留（未来 VideoToolbox / Metal / AudioUnit）
#   android/  Android 平台后端预留（未来 MediaCodec / Vulkan-GLES / AAudio）

add_library(mediaflow_platform INTERFACE)
add_library(mediaflow::platform ALIAS mediaflow_platform)
target_link_libraries(mediaflow_platform INTERFACE mediaflow::hal)

add_subdirectory(common)

if(WIN32 AND MEDIAFLOW_BUILD_DESKTOP_PREVIEW)
  add_subdirectory(windows)
elseif(APPLE)
  add_subdirectory(ios)
elseif(ANDROID)
  add_subdirectory(android)
endif()
