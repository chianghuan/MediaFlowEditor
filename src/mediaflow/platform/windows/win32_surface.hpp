// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 桌面输出面：Win32 窗口 + Vulkan GPU（优先，零回读上屏 + 显示器色域修正）/ CPU 兜底。
//
// 合成按草稿画布出图，本实现按视口等比缩放并留黑边后提交窗口。
// 头文件仅平台层引用，编辑器层只看到 editor::VideoSurface。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#if defined(MEDIAFLOW_HAS_VULKAN)
#include "mediaflow/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "mediaflow/platform/windows/win32_window.hpp"

namespace mediaflow::platform::windows {

struct DesktopSurfaceConfig {
  std::uint32_t width = 640;
  std::uint32_t height = 360;
  std::wstring title;
  bool prefer_vulkan = true;
};

class DesktopVideoSurface final : public editor::VideoSurface {
 public:
  explicit DesktopVideoSurface(DesktopSurfaceConfig config);
  ~DesktopVideoSurface() override;

  DesktopVideoSurface(const DesktopVideoSurface&) = delete;
  DesktopVideoSurface& operator=(const DesktopVideoSurface&) = delete;

  core::Status create();
  int run_message_loop();
  void close() noexcept;
  bool is_open() const noexcept;
  bool using_vulkan() const noexcept { return use_vulkan_; }
  // 键盘按下回调（虚拟键码，见 VK_*），透传给窗口。
  void set_key_callback(DesktopWindow::KeyCallback callback);
  // 左上角文本叠层，透传给窗口。
  void set_overlay_provider(DesktopWindow::OverlayProvider provider);
  // 底部进度条状态提供器，透传给窗口。
  void set_progress_provider(DesktopWindow::ProgressProvider provider);
  // 底部进度条拖拽回调，透传给窗口。
  void set_scrub_callback(DesktopWindow::ScrubCallback callback);

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  editor::SurfaceInfo info() const override;
  hal::IRenderer& renderer() noexcept override;
  void on_pipeline_destroy() noexcept override;

  // 诊断：最近一次呈现的缩放落点与视口缓冲尺寸。
  editor::PresentRect last_rect() const noexcept { return last_rect_; }
  std::uint64_t presented() const noexcept { return presented_; }
  const std::vector<std::uint8_t>& last_buffer() const noexcept { return scaled_; }

 private:
  // 注意成员声明顺序：vulkan_renderer_ 必须在 window_ 之前，保证析构时 window_ 先销毁
  // VulkanSwapchain 与 VkSurfaceKHR，再销毁 VkDevice / VkInstance。
#if defined(MEDIAFLOW_HAS_VULKAN)
  std::unique_ptr<vulkan::VulkanRenderer> vulkan_renderer_;
#endif
  common::DesktopCpuRenderer cpu_renderer_;
  DesktopWindow window_;
  DesktopPresenter presenter_;
  bool use_vulkan_ = false;
  std::vector<std::uint8_t> scaled_;
  editor::PresentRect last_rect_;
  std::uint64_t presented_ = 0;
};

}  // namespace mediaflow::platform::windows
