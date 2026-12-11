// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Vulkan 平台层内部共享头：仅供 src/mediaflow/platform/vulkan/*.cpp 使用。

#include <vulkan/vulkan.h>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/platform/vulkan/vulkan_gpu_context.hpp"

namespace mediaflow::platform::vulkan {

struct VulkanPlane {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 必须以 hal::GpuTexture 为首成员，保证 FrameRef::as<hal::GpuTexture>() 合法可用（D17）。
struct VulkanTextureStorage {
  hal::GpuTexture texture{};
  VkDevice device = VK_NULL_HANDLE;
  std::size_t plane_count = 0;
  std::array<VulkanPlane, 3> planes{};

  // 仅作为单平面渲染目标时按需缓存（BGRA8 / RGBA8 各自对应兼容 RenderPass）。
  VkFramebuffer cached_framebuffer = VK_NULL_HANDLE;
  VkRenderPass cached_render_pass = VK_NULL_HANDLE;

  // 仅 cpu_buffer 输出形态使用：HOST_VISIBLE | HOST_COHERENT 持久映射回读缓冲，
  // texture.native_texture 直接指向 mapped_ptr，GPU CopyImageToBuffer 完成后零额外拷贝。
  VkBuffer readback_buffer = VK_NULL_HANDLE;
  VkDeviceMemory readback_memory = VK_NULL_HANDLE;
  void* readback_mapped = nullptr;
  VkDeviceSize readback_size = 0;

  core::FrameRef owner;

  void destroy_gpu_resources() noexcept;
  ~VulkanTextureStorage();
};

struct VulkanGpuContext::Impl {
  struct PoolEntry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  struct PendingFence {
    VkFence fence = VK_NULL_HANDLE;
    std::shared_ptr<core::CallbackAwaiter> awaiter;
    std::function<void()> on_complete;
  };

  explicit Impl(VulkanContextOptions opts);
  ~Impl();

  bool init_instance_and_device(const VulkanContextOptions& opts);
  std::uint32_t find_memory_type(std::uint32_t type_filter,
                                 VkMemoryPropertyFlags properties) const noexcept;
  bool ensure_staging_buffer(VkDeviceSize required_bytes) noexcept;
  bool create_image_plane(VkFormat format, std::uint32_t width, std::uint32_t height,
                          VkImageUsageFlags usage, VulkanPlane& out) noexcept;
  bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                     VkBuffer& out_buffer, VkDeviceMemory& out_memory) noexcept;
  bool upload_planes_locked(VulkanTextureStorage& storage, const std::uint8_t* src,
                            hal::PixelFormat fmt, std::uint32_t width,
                            std::uint32_t height) noexcept;

  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor);
  void enqueue_fence(VkFence fence, std::shared_ptr<core::CallbackAwaiter> awaiter,
                     std::function<void()> on_complete);
  void drain_fences() noexcept;
  void clear_pools() noexcept;
  void watcher_loop();

  core::ThreadPoolExecutor gpu_pool;
  core::SerialExecutor strand;

  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue graphics_queue = VK_NULL_HANDLE;
  std::uint32_t graphics_queue_family = UINT32_MAX;
  bool has_swapchain = false;
  bool has_swapchain_colorspace = false;

  // 保护 graphics_queue 提交、upload_cmd_pool 与 staging_buffer（供 render / import / swapchain 共用）。
  std::mutex queue_mutex;
  VkCommandPool upload_cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer upload_cmd = VK_NULL_HANDLE;
  VkFence upload_fence = VK_NULL_HANDLE;

  VkBuffer staging_buffer = VK_NULL_HANDLE;
  VkDeviceMemory staging_memory = VK_NULL_HANDLE;
  void* staging_mapped = nullptr;
  VkDeviceSize staging_capacity = 0;

  std::mutex pools_mutex;
  std::vector<PoolEntry> pools;

  // 独立 FIFO Fence 监控线程：零轮询等待 GPU 完成后唤醒协程并回收命令槽与源帧引用。
  std::mutex watcher_mutex;
  std::condition_variable watcher_cv;
  std::deque<PendingFence> pending_fences;
  bool watcher_stop = false;
  std::thread watcher_thread;
};

// 工具函数：插入标准 VkImageMemoryBarrier。
void vk_cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                             VkImageLayout new_layout, VkPipelineStageFlags src_stage,
                             VkPipelineStageFlags dst_stage, VkAccessFlags src_access,
                             VkAccessFlags dst_access) noexcept;

// 工具函数：用 SPIR-V 字节数组创建 VkShaderModule。
VkShaderModule vk_create_shader_module(VkDevice device, const std::uint32_t* code,
                                       std::size_t word_count) noexcept;

}  // namespace mediaflow::platform::vulkan
