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

  // 上传槽：staging 缓冲 + 命令缓冲 + fence 三件套。异步上传后 GPU 仍可能在读
  // staging 数据，因此按环复用，只在上一次提交完成后再覆盖同一槽。
  struct UploadSlot {
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize capacity = 0;
    bool in_flight = false;
  };

  explicit Impl(VulkanContextOptions opts);
  ~Impl();

  bool init_instance_and_device(const VulkanContextOptions& opts);
  bool create_timeline_semaphore() noexcept;
  std::uint32_t find_memory_type(std::uint32_t type_filter,
                                 VkMemoryPropertyFlags properties) const noexcept;
  bool ensure_upload_slot(UploadSlot& slot, VkDeviceSize required_bytes) noexcept;
  UploadSlot* acquire_upload_slot_locked(VkDeviceSize required_bytes) noexcept;
  bool create_image_plane(VkFormat format, std::uint32_t width, std::uint32_t height,
                          VkImageUsageFlags usage, VulkanPlane& out) noexcept;
  bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                     VkBuffer& out_buffer, VkDeviceMemory& out_memory) noexcept;

  // 以下 *_locked 接口要求调用方已持有 queue_mutex（提交顺序即 timeline 序号顺序）。
  std::uint64_t last_timeline_seq_locked() const noexcept { return timeline_value; }
  std::uint64_t next_timeline_seq_locked() noexcept;
  bool submit_locked(VkCommandBuffer cmd, VkFence fence, std::uint64_t wait_seq,
                     std::uint64_t signal_seq) noexcept;
  bool upload_planes_locked(VulkanTextureStorage& storage, const std::uint8_t* src,
                            hal::PixelFormat fmt, std::uint32_t width, std::uint32_t height,
                            std::uint64_t* out_seq) noexcept;

  bool wait_timeline(std::uint64_t seq) noexcept;
  bool timeline_available() const noexcept { return timeline_sem != VK_NULL_HANDLE; }

  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor);
  void enqueue_fence(VkFence fence, std::shared_ptr<core::CallbackAwaiter> awaiter,
                     std::function<void()> on_complete);
  void drain_fences() noexcept;
  void clear_pools() noexcept;
  void watcher_loop();

  core::ThreadPoolExecutor gpu_pool;
  core::SerialExecutor strand;

  VkInstance instance = VK_NULL_HANDLE;
  std::uint32_t instance_api_version = VK_API_VERSION_1_0;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue graphics_queue = VK_NULL_HANDLE;
  std::uint32_t graphics_queue_family = UINT32_MAX;
  bool has_swapchain = false;
  bool has_swapchain_colorspace = false;
  bool has_timeline = false;

  // 共享 timeline semaphore：所有渲染/上传提交在此 semaphore 上单调递增取值。
  // 帧只需携带序号即可跨节点表达依赖；驱动不支持 timeline 时保持 VK_NULL_HANDLE，
  // 各提交退回同步等待（行为与引入异步前一致）。
  VkSemaphore timeline_sem = VK_NULL_HANDLE;
  std::uint64_t timeline_value = 0;

  // 保护 graphics_queue 提交、upload_slots 与 timeline 计数（render / import / swapchain 共用）。
  std::mutex queue_mutex;
  std::vector<UploadSlot> upload_slots;
  std::size_t upload_cursor = 0;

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
