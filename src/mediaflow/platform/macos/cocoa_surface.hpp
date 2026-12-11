// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// macOS 桌面输出面：AppKit 窗口 + CPU 渲染器 + 呈现。
//
// 合成按草稿画布出图，本实现按视口等比缩放并留黑边后提交窗口。
// 头文件仅平台层引用，编辑器层只看到 editor::VideoSurface。

#include <cstdint>
#include <string>
#include <vector>

#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/platform/apple/metal_renderer.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "mediaflow/platform/macos/cocoa_window.hpp"

namespace mediaflow::platform::macos {

struct DesktopSurfaceConfig {
  std::uint32_t width = 640;
  std::uint32_t height = 360;
  std::string title;
  bool prefer_metal = true;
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
  // 键盘按下回调，透传给窗口。
  void set_key_callback(DesktopWindow::KeyCallback callback);
  // 左上角文本叠层，透传给窗口。
  void set_overlay_provider(DesktopWindow::OverlayProvider provider);
  // 底部进度条状态与拖拽回调，透传给窗口。
  void set_progress_provider(DesktopWindow::ProgressProvider provider);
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
  DesktopWindow window_;
  DesktopPresenter presenter_;
  apple::MetalRenderer metal_renderer_;
  common::DesktopCpuRenderer cpu_renderer_;
  bool use_metal_ = false;
  std::vector<std::uint8_t> scaled_;
  editor::PresentRect last_rect_;
  std::uint64_t presented_ = 0;
};

}  // namespace mediaflow::platform::macos
