// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// VulkanRenderer 内部拆分头，不属于公开 API，仅供本目录 *.cpp 包含。
//
// 同一个渲染器实现按职责拆成三个翻译单元：
//   vulkan_renderer.cpp               —— 公共入口 / 管线与 RenderPass 工厂 / 命令槽池
//   vulkan_color_convert_renderer.cpp —— 单轨色彩归一化（supports_input + convert）
//   vulkan_compositor_renderer.cpp    —— 多轨图层合成（render）
//
// 三者必须共享同一份 Impl：device、提交队列、timeline 序号、命令槽池与纹理池都只有
// 一份，因此对外仍然是单个 VulkanRenderer 实例（同时实现 hal::IRenderer 与
// hal::IColorConvertRenderer），不存在两个可独立构造的 renderer。
//
// 未来加入 Effect 等跨节点融合时，命令缓冲的归属需要上移到节点，故 acquire_slot /
// release_slot 仍留在 Impl 上，而不是下放到各实现单元内部。

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "mediaflow/platform/vulkan/vulkan_internal.hpp"
#include "mediaflow/platform/vulkan/vulkan_renderer.hpp"

namespace mediaflow::platform::vulkan {

inline constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
inline constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
inline constexpr std::uint32_t kMaxTextureSize = 8192;
inline constexpr std::uint32_t kMaxLayerCount = 64;

// convert 片元的 push constant，须与 shaders/color_convert*.frag 的 layout 逐字节一致。
struct ColorConvertPushConstants {
  float y_offset = 16.0F / 255.0F;
  float y_scale = 255.0F / 219.0F;
  float r_v = 1.5748F;
  float g_u = -0.187324F;
  float g_v = -0.468124F;
  float b_u = 1.8556F;
  float chroma_scale = 255.0F / 224.0F;
  std::uint32_t flags = 0;
  float gamut_row0[4] = {1.0F, 0.0F, 0.0F, 0.0F};
  float gamut_row1[4] = {0.0F, 1.0F, 0.0F, 0.0F};
  float gamut_row2[4] = {0.0F, 0.0F, 1.0F, 0.0F};
};
static_assert(sizeof(ColorConvertPushConstants) == 80);

// compose 片元的 push constant，须与 shaders/compose.* 的 layout 逐字节一致。
struct ComposePushConstants {
  float col0[4];
  float col1[4];
  float col2[4];
  float col3[4];
  float src_size[2];
  float dst_size[2];
  float opacity;
  std::uint32_t multiply_mode;
  std::uint32_t pad0;
  std::uint32_t pad1;
};
static_assert(sizeof(ComposePushConstants) == 96);

// 一次提交所需的 Vulkan 对象组；由 Impl 池化复用，GPU 完成后才归还空闲表。
struct CommandSlot {
  VkDevice device = VK_NULL_HANDLE;
  VkCommandPool cmd_pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  ~CommandSlot();
};

// 输出纹理单平面 framebuffer：首次使用时按 RenderPass 创建并缓存。
VkFramebuffer ensure_framebuffer(VulkanTextureStorage& storage, VkRenderPass rp) noexcept;

struct VulkanRenderer::Impl {
  explicit Impl(VulkanGpuContext& ctx);
  ~Impl();

  // 空闲表为空时新建一个槽位（不阻塞等待 GPU，异步路径需要无限槽位）。
  CommandSlot* acquire_slot();
  void release_slot(CommandSlot* slot) noexcept;

  VulkanGpuContext::Impl* ctx_impl = nullptr;
  bool ready = false;
  bool configured = false;
  hal::RendererConfig config{};
  std::atomic<std::int64_t> latency_ns{0};

  VkSampler linear_sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_1 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_2 = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_3 = VK_NULL_HANDLE;

  VkPipelineLayout layout_nv12 = VK_NULL_HANDLE;
  VkPipelineLayout layout_yuv420p = VK_NULL_HANDLE;
  VkPipelineLayout layout_rgb = VK_NULL_HANDLE;
  VkPipelineLayout layout_compose = VK_NULL_HANDLE;

  std::array<VkRenderPass, 2> rp_convert{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkRenderPass, 2> rp_compose{VK_NULL_HANDLE, VK_NULL_HANDLE};

  std::array<VkPipeline, 2> pso_nv12{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, 2> pso_yuv420p{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<VkPipeline, 2> pso_rgb{VK_NULL_HANDLE, VK_NULL_HANDLE};
  std::array<std::array<VkPipeline, 3>, 2> pso_compose{};

  std::mutex slot_mutex;
  std::vector<std::unique_ptr<CommandSlot>> all_slots;
  std::vector<CommandSlot*> free_slots;
};

}  // namespace mediaflow::platform::vulkan
