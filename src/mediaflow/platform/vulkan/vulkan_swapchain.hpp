// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 平台无关 Vulkan SwapChain 呈现器：
// - 接收平台窗口壳创建的不透明 VkSurfaceKHR（uint64_t 编码）；
// - 完成 VK_COLOR_SPACE_SRGB_NONLINEAR_KHR SwapChain 管理、窗口尺寸变化重建、
//   视口等比缩放（黑边）、可选显示器色域 3×3 修正以及透明 UI 叠层（进度条/读秒）混合；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>。

#include <array>
#include <cstdint>
#include <memory>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/platform/vulkan/vulkan_gpu_context.hpp"

namespace mediaflow::platform::vulkan {

// 工作空间（BT.709 / sRGB）→ 目标显示器原生色域的线性光 3×3 变换矩阵。
// 当系统已由 DWM/ACM/HDR 接管色彩管理，或显示器本身为标准 sRGB 时，enabled 保持 false。
struct DisplayColorTransform {
  bool enabled = false;
  std::array<float, 4> row0{1.0F, 0.0F, 0.0F, 0.0F};
  std::array<float, 4> row1{0.0F, 1.0F, 0.0F, 0.0F};
  std::array<float, 4> row2{0.0F, 0.0F, 1.0F, 0.0F};
};

// 可选 UI 叠层位图（BGRA8 直通 Alpha），仅在 generation 变化时重新上传 GPU。
struct OverlayBitmap {
  const std::uint8_t* bgra = nullptr;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint64_t generation = 0;
};

class VulkanSwapchain {
 public:
  VulkanSwapchain(VulkanGpuContext& context, std::uint64_t vk_surface_handle);
  ~VulkanSwapchain();

  VulkanSwapchain(const VulkanSwapchain&) = delete;
  VulkanSwapchain& operator=(const VulkanSwapchain&) = delete;

  bool valid() const noexcept;

  // 提交一帧工作空间原生纹理上屏；video_frame 允许为空（仅刷新叠层或清黑）。
  core::Status present(const core::FrameRef& video_frame, std::uint32_t viewport_width,
                       std::uint32_t viewport_height, std::uint32_t rect_x, std::uint32_t rect_y,
                       std::uint32_t rect_w, std::uint32_t rect_h,
                       const DisplayColorTransform& display_color,
                       const OverlayBitmap* overlay = nullptr);

  // 仅使用上一帧已提交的视频纹理重绘（用于暂停时更新叠层/拖拽进度条）。
  core::Status represent_overlay(std::uint32_t viewport_width, std::uint32_t viewport_height,
                                 const DisplayColorTransform& display_color,
                                 const OverlayBitmap* overlay);

  // 释放缓存的视频帧引用（在停播拆图前调用，避免钉住渲染器纹理池）。
  void release_cached_frame() noexcept;

  // 销毁 SwapChain 及关联渲染资源（不销毁外部传入的 VkSurfaceKHR，由平台窗口壳负责销毁）。
  void destroy() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::vulkan
