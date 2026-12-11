# 平台后端层：按目标平台明确分目录组织。
#
# 目录约定：
#   common/   跨平台参考/CPU 实现（零 OS SDK，所有平台可编译与单测）
#   apple/    Apple 共享原生后端（macOS & iOS 共用：VideoToolbox / ImageIO / Metal）
#   vulkan/   非 Apple 共享 GPU 后端（Windows / Linux / Android / 鸿蒙共用；零 OS SDK 依赖）
#   windows/  Windows 平台后端（Win32 窗口、Surface、WASAPI 音频、WIC 图片、显示器色彩管理）
#   macos/    macOS 平台后端（AppKit 窗口、Surface、CoreAudio 音频；开发期桌面预览）
#   ios/      iOS 平台后端预留（Metal / AudioUnit）
#   android/  Android 平台后端预留（未来 MediaCodec / Vulkan / AAudio）
#   linux/    Linux 平台后端预留（无头 CLI 一等公民；未来 VA-API / Vulkan / PipeWire）
#   ohos/     鸿蒙平台后端预留（未来 AVCodec Kit / Image Kit / OHAudio / Vulkan）

option(MEDIAFLOW_ENABLE_VULKAN "在非 Apple 平台启用共享 Vulkan GPU 渲染后端" ON)

add_library(mediaflow_platform INTERFACE)
add_library(mediaflow::platform ALIAS mediaflow_platform)
target_link_libraries(mediaflow_platform INTERFACE mediaflow::hal)

add_subdirectory(common)

set(MEDIAFLOW_VULKAN_FOUND FALSE)
if(NOT APPLE AND MEDIAFLOW_ENABLE_VULKAN)
  add_subdirectory(vulkan)
endif()
set(MEDIAFLOW_VULKAN_FOUND ${MEDIAFLOW_VULKAN_FOUND} PARENT_SCOPE)

if(WIN32 AND MEDIAFLOW_BUILD_DESKTOP_PREVIEW)
  add_subdirectory(windows)
elseif(APPLE)
  add_subdirectory(apple)
  add_subdirectory(ios)
  if(NOT IOS AND MEDIAFLOW_BUILD_DESKTOP_PREVIEW)
    add_subdirectory(macos)
  endif()
elseif(ANDROID)
  add_subdirectory(android)
elseif(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  add_subdirectory(ohos)
elseif(UNIX)
  add_subdirectory(linux)
endif()
