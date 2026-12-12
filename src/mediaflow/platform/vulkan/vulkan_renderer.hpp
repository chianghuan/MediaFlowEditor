// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 跨平台 Vulkan GPU 渲染器（Windows / Linux / Android / 鸿蒙共用）：
// - 实现 hal::ICompositorRenderer（多轨有序合成：4×4 transform / opacity / source_over / add / multiply）；
// - 实现 hal::IColorConvertRenderer（单轨 Pass：NV12 / YUV420P / BGRA8 / RGBA8，
//   硬件双线性色度上采样 + Range/Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化）；
// - 同时支持 native_texture（预览零回读上屏）与 cpu_buffer（导出/抓帧/单测回读）输出；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>。

#include <chrono>
#include <memory>
#include <string_view>

#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/platform/vulkan/vulkan_gpu_context.hpp"

namespace mediaflow::platform::vulkan {

inline constexpr std::string_view kVulkanRendererName = "vulkan";

class VulkanRenderer final : public hal::IRenderer,
                             public hal::ICompositorRenderer,
                             public hal::IColorConvertRenderer {
 public:
  explicit VulkanRenderer(VulkanContextOptions options = {});
  ~VulkanRenderer() override;

  VulkanRenderer(const VulkanRenderer&) = delete;
  VulkanRenderer& operator=(const VulkanRenderer&) = delete;

  bool valid() const noexcept;

  // ---- hal::ICompositorRenderer ----------------------------------------
  hal::RendererCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::RendererConfig& config) override;
  core::Task<core::Expected<hal::RenderResult>> render(const hal::RenderRequest& request,
                                                       const core::VideoToken& token) override;
  std::chrono::nanoseconds latency() const noexcept override;

  // ---- hal::IRenderer --------------------------------------------------
  hal::IGpuContext& context() noexcept override;
  hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }
  hal::IColorConvertRenderer* color_convert_renderer() noexcept override { return this; }

  // ---- hal::IColorConvertRenderer --------------------------------------
  bool supports_input(hal::PixelFormat format) const noexcept override;
  core::Task<core::Expected<hal::RenderResult>> render(const hal::ColorConvertRequest& request,
                                                       const core::VideoToken& token) override;

  // 停播排空后调用，等待 GPU 空闲并释放 Vulkan 纹理池与上游引用。
  void reset_pools() noexcept;

  VulkanGpuContext& vulkan_context() noexcept { return context_; }

 private:
  struct Impl;
  VulkanGpuContext context_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::vulkan
