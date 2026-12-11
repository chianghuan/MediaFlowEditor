// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 平台输出面（design D2/D3）。
//
// 合成始终按草稿画布尺寸出图，输出面负责把画面缩放到自身视口呈现，并提供
// 渲染设备与图拆除钩子。本头不包含任何平台头：桌面窗口、移动端原生视口等
// 具体实现分别位于平台层。
//
// 生命周期：输出面由宿主创建，必须比播放器存活更久。播放器在销毁图之前调用
// on_pipeline_destroy()，使渲染设备内的纹理池先于图内阶段释放。

#include <cstdint>

#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::editor {

// 视口尺寸（设备像素）。与画布尺寸无关，可随窗口尺寸变化。
struct SurfaceInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

class VideoSurface : public core::IFramePresenter {
 public:
  ~VideoSurface() override = default;

  // 当前视口尺寸。
  virtual SurfaceInfo info() const = 0;

  // 上传与合成使用的渲染设备；后端保证它与视口属于同一上下文。
  virtual hal::IRenderer& renderer() noexcept = 0;

  // 视口画幅填充模式（默认 FillMode::aspect_fit）；具体平台 Surface 可覆写以支持实时切换。
  virtual void set_fill_mode(FillMode /*mode*/) noexcept {}
  virtual FillMode fill_mode() const noexcept { return FillMode::aspect_fit; }

  // 图析构前的拆除回调：释放渲染设备中持有上游 FrameRef 的纹理池。
  // 播放器保证在此之前已完成停播与在途排空。
  virtual void on_pipeline_destroy() noexcept = 0;
};

}  // namespace mediaflow::editor
