// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 跨平台 Vulkan GPU 上下文（Windows / Linux / Android / 鸿蒙共用；Apple 使用 Metal）：
// - 持有 VkInstance / VkPhysicalDevice / VkDevice / Graphics VkQueue；
// - 拥有独立专属 1 线程 GPU 编码/提交执行器（与通用 CPU pool 物理隔离）；
// - 按 (TextureKind, PixelFormat, width, height) 池化管理 VkImage / VkImageView / 显存与回读缓冲；
// - 零 OS SDK 头文件、零 <vulkan/vulkan.h>，可被纯 C++ 编译单元包含。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::vulkan {

struct VulkanContextOptions {
  // 平台壳按需传入的实例扩展名（如 Windows 传 VK_KHR_surface / VK_KHR_win32_surface）。
  std::vector<std::string> required_instance_extensions;
  std::vector<std::string> optional_instance_extensions;
  // 需要呈现到窗口 SwapChain 时开启（请求 VK_KHR_swapchain 设备扩展）。
  bool enable_swapchain = false;
};

class VulkanGpuContext final : public hal::IGpuContext {
 public:
  explicit VulkanGpuContext(VulkanContextOptions options = {});
  ~VulkanGpuContext() override;

  VulkanGpuContext(const VulkanGpuContext&) = delete;
  VulkanGpuContext& operator=(const VulkanGpuContext&) = delete;

  bool valid() const noexcept;
  bool swapchain_supported() const noexcept;
  bool swapchain_colorspace_supported() const noexcept;

  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override;
  core::Expected<hal::ImportedTexture> import_texture(
      const hal::ExternalTexture& external) override;

  // 阻塞等待帧的 GPU 提交完成（呈现 / 回读等必须读到最终像素的路径）。
  bool wait_cpu(core::FrameSync sync) override;

  // 停播排空后调用：等待 GPU 空闲并释放纹理池及上游 FrameRef owner。
  void clear_pools() noexcept;

  // 供平台窗口壳（如 Win32 / X11 / Android）创建 VkSurfaceKHR 时读取不透明 VkInstance 句柄。
  void* native_instance() const noexcept;
  void* native_physical_device() const noexcept;
  void* native_device() const noexcept;
  std::uint32_t graphics_queue_family() const noexcept;

  // 供同层 VulkanRenderer / VulkanSwapchain 访问内部状态（不对外暴露 Vulkan 头文件）。
  struct Impl;
  Impl* impl() noexcept { return impl_.get(); }
  const Impl* impl() const noexcept { return impl_.get(); }

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::vulkan
