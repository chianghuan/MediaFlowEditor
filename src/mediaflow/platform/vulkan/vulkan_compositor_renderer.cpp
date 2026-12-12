// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

// Compositor Renderer：多轨图层合成 Pass。
//
// 按 request.layers 的顺序在同一个 RenderPass 内逐层绘制（4×4 transform / opacity /
// source_over·add·multiply），一次提交完成整帧合成；native_texture 输出异步返回，
// cpu_buffer 输出（导出 / 抓帧 / 单测）在返回前强制等到主机可见像素。
// 管线、命令槽与提交都来自 vulkan_renderer.cpp 建立的同一份 Impl。

#include "mediaflow/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::platform::vulkan {

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid() || !impl_->configured) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::ErrorCode::invalid_argument;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc = impl_->config.output;
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = out_handle.as<VulkanTextureStorage>();
  out_storage->texture.color = impl_->config.output_color;
  out_storage->texture.completion_fence = 0;

  const std::size_t fmt_idx = out_desc.format == hal::PixelFormat::rgba8 ? 1U : 0U;
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_compose[fmt_idx]);
  if (fb == VK_NULL_HANDLE) {
    co_return core::ErrorCode::render_failed;
  }

  CommandSlot* slot = impl_->acquire_slot();
  if (slot == nullptr) {
    co_return core::ErrorCode::render_failed;
  }

  VkDevice dev = impl_->ctx_impl->device;
  vkResetCommandBuffer(slot->cmd, 0);
  vkResetDescriptorPool(dev, slot->desc_pool, 0);

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkClearValue clear_val{};
  clear_val.color = {{0.0F, 0.0F, 0.0F, 1.0F}};

  VkRenderPassBeginInfo rp_begin{};
  rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rp_begin.renderPass = impl_->rp_compose[fmt_idx];
  rp_begin.framebuffer = fb;
  rp_begin.renderArea.offset = {0, 0};
  rp_begin.renderArea.extent = {out_desc.width, out_desc.height};
  rp_begin.clearValueCount = 1;
  rp_begin.pClearValues = &clear_val;

  vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(out_desc.width);
  vp.height = static_cast<float>(out_desc.height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(slot->cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {out_desc.width, out_desc.height};
  vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

  auto held_frames = std::make_shared<std::vector<core::FrameRef>>();
  held_frames->reserve(request.layers.size() + 1U);

  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const auto* src_storage = layer.texture.as<VulkanTextureStorage>();
    if (src_storage == nullptr || src_storage->texture.width == 0 ||
        src_storage->texture.height == 0) {
      continue;
    }
    if (src_storage->plane_count == 0 || src_storage->planes[0].view == VK_NULL_HANDLE) {
      vkCmdEndRenderPass(slot->cmd);
      impl_->release_slot(slot);
      co_return core::ErrorCode::unsupported_format;
    }

    VkDescriptorSetAllocateInfo ds_alloc{};
    ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ds_alloc.descriptorPool = slot->desc_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &impl_->set_layout_1;
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
      vkCmdEndRenderPass(slot->cmd);
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }

    VkDescriptorImageInfo img_info{};
    img_info.sampler = impl_->linear_sampler;
    img_info.imageView = src_storage->planes[0].view;
    img_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = desc_set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &img_info;
    vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);

    const std::size_t blend_idx =
        layer.blend == hal::BlendMode::add
            ? 1U
            : (layer.blend == hal::BlendMode::multiply ? 2U : 0U);
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                      impl_->pso_compose[fmt_idx][blend_idx]);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, impl_->layout_compose, 0,
                            1, &desc_set, 0, nullptr);

    ComposePushConstants pc{};
    for (int i = 0; i < 4; ++i) {
      pc.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
      pc.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
      pc.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
      pc.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
    }
    pc.src_size[0] = static_cast<float>(src_storage->texture.width);
    pc.src_size[1] = static_cast<float>(src_storage->texture.height);
    pc.dst_size[0] = static_cast<float>(out_desc.width);
    pc.dst_size[1] = static_cast<float>(out_desc.height);
    pc.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    pc.multiply_mode = layer.blend == hal::BlendMode::multiply ? 1U : 0U;

    vkCmdPushConstants(slot->cmd, impl_->layout_compose,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                       &pc);
    vkCmdDraw(slot->cmd, 4, 1, 0, 0);
    held_frames->push_back(layer.texture);
  }

  vkCmdEndRenderPass(slot->cmd);

  if (out_desc.kind == hal::TextureKind::cpu_buffer) {
    if (out_storage->readback_buffer == VK_NULL_HANDLE || out_storage->readback_mapped == nullptr) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
    vk_cmd_transition_image(slot->cmd, out_storage->planes[0].image,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {out_desc.width, out_desc.height, 1};
    vkCmdCopyImageToBuffer(slot->cmd, out_storage->planes[0].image,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out_storage->readback_buffer, 1,
                           &region);

    VkMemoryBarrier mem_barrier{};
    mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mem_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mem_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(slot->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &mem_barrier, 0, nullptr, 0, nullptr);
    out_storage->planes[0].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  } else {
    out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));
  held_frames->push_back(out_frame);

  // 回读输出（导出 / 抓帧）必须在返回前拿到主机可见像素，其余路径异步返回。
  const bool async =
      impl_->ctx_impl->timeline_available() && out_desc.kind != hal::TextureKind::cpu_buffer;
  std::shared_ptr<core::CallbackAwaiter> done;
  if (!async) {
    done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  }

  std::uint64_t wait_seq = 0;
  for (const hal::RenderLayer& layer : request.layers) {
    if (layer.texture.valid()) {
      wait_seq = std::max(wait_seq, layer.texture.sync().seq);
    }
  }

  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    // 除图层真实依赖外，再等上一次分配的序号：把同队列的提交串成显式内存依赖链。
    wait_seq = std::max(wait_seq, impl_->ctx_impl->last_timeline_seq_locked());
    seq = impl_->ctx_impl->next_timeline_seq_locked();
    vkResetFences(dev, 1, &slot->fence);
    if (!impl_->ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done, [renderer_impl, slot, held_frames]() mutable {
    held_frames.reset();
    renderer_impl->release_slot(slot);
  });

  if (async) {
    out_frame.set_sync(core::FrameSync{seq});
    out_storage->texture.completion_fence = seq;
  } else {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  impl_->latency_ns.store(elapsed.count(), std::memory_order_relaxed);
  co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
}

}  // namespace mediaflow::platform::vulkan
