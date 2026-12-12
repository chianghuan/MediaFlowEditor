// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

// Color Convert Renderer：单轨色彩归一化 Pass。
//
// 输入 NV12 / YUV420P / BGRA8 / RGBA8，在片元着色器内一次性完成
//   Range(limited/full) + YUV→RGB Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化，
// 输出 BGRA8 / RGBA8 native_texture 或 cpu_buffer。
// 这里的管线、命令槽与提交都来自 vulkan_renderer.cpp 建立的同一份 Impl。

#include "mediaflow/platform/vulkan/vulkan_renderer_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::platform::vulkan {
namespace {

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct PrimariesXy {
  double rx, ry, gx, gy, bx, by;
};

PrimariesXy primaries_xy(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt601:
      return {0.630, 0.340, 0.310, 0.595, 0.155, 0.070};
    case hal::ColorPrimaries::display_p3:
      return {0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
    case hal::ColorPrimaries::bt2020:
      return {0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
    case hal::ColorPrimaries::bt709:
    case hal::ColorPrimaries::unspecified:
    default:
      return {0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
  }
}

Mat3 invert_mat3(const Mat3& a) noexcept {
  const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
  const double c01 = -(a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]);
  const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
  const double c10 = -(a.m[0][1] * a.m[2][2] - a.m[0][2] * a.m[2][1]);
  const double c11 = a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0];
  const double c12 = -(a.m[0][0] * a.m[2][1] - a.m[0][1] * a.m[2][0]);
  const double c20 = a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1];
  const double c21 = -(a.m[0][0] * a.m[1][2] - a.m[0][2] * a.m[1][0]);
  const double c22 = a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0];
  const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
  if (std::abs(det) < 1e-12) {
    return Mat3{};
  }
  const double inv = 1.0 / det;
  Mat3 r;
  r.m[0][0] = c00 * inv;
  r.m[0][1] = c10 * inv;
  r.m[0][2] = c20 * inv;
  r.m[1][0] = c01 * inv;
  r.m[1][1] = c11 * inv;
  r.m[1][2] = c21 * inv;
  r.m[2][0] = c02 * inv;
  r.m[2][1] = c12 * inv;
  r.m[2][2] = c22 * inv;
  return r;
}

Mat3 mul_mat3(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    }
  }
  return r;
}

Mat3 rgb_to_xyz_mat3(hal::ColorPrimaries p) noexcept {
  constexpr double kD65X = 0.3127;
  constexpr double kD65Y = 0.3290;
  const PrimariesXy xy = primaries_xy(p);
  Mat3 basis;
  basis.m[0][0] = xy.rx / xy.ry;
  basis.m[1][0] = 1.0;
  basis.m[2][0] = (1.0 - xy.rx - xy.ry) / xy.ry;
  basis.m[0][1] = xy.gx / xy.gy;
  basis.m[1][1] = 1.0;
  basis.m[2][1] = (1.0 - xy.gx - xy.gy) / xy.gy;
  basis.m[0][2] = xy.bx / xy.by;
  basis.m[1][2] = 1.0;
  basis.m[2][2] = (1.0 - xy.bx - xy.by) / xy.by;

  const double wx = kD65X / kD65Y;
  const double wy = 1.0;
  const double wz = (1.0 - kD65X - kD65Y) / kD65Y;
  const Mat3 inv_b = invert_mat3(basis);
  const double sr = inv_b.m[0][0] * wx + inv_b.m[0][1] * wy + inv_b.m[0][2] * wz;
  const double sg = inv_b.m[1][0] * wx + inv_b.m[1][1] * wy + inv_b.m[1][2] * wz;
  const double sb = inv_b.m[2][0] * wx + inv_b.m[2][1] * wy + inv_b.m[2][2] * wz;

  Mat3 res;
  for (int row = 0; row < 3; ++row) {
    res.m[row][0] = basis.m[row][0] * sr;
    res.m[row][1] = basis.m[row][1] * sg;
    res.m[row][2] = basis.m[row][2] * sb;
  }
  return res;
}

ColorConvertPushConstants make_color_push_constants(const hal::ColorInfo& src,
                                                    const hal::ColorInfo& dst, int rotation_cw,
                                                    bool flip_horizontal) noexcept {
  ColorConvertPushConstants pc{};
  const bool full_range = src.range == hal::ColorRange::full;
  pc.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  pc.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
  pc.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);

  switch (src.matrix) {
    case hal::MatrixCoefficients::bt601:
      pc.r_v = 1.402F;
      pc.g_u = -0.344136F;
      pc.g_v = -0.714136F;
      pc.b_u = 1.772F;
      break;
    case hal::MatrixCoefficients::bt2020_ncl:
      pc.r_v = 1.4746F;
      pc.g_u = -0.164553F;
      pc.g_v = -0.571353F;
      pc.b_u = 1.8814F;
      break;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      pc.r_v = 1.5748F;
      pc.g_u = -0.187324F;
      pc.g_v = -0.468124F;
      pc.b_u = 1.8556F;
      break;
  }

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  std::uint32_t rot_bits = 0;
  if (norm_rot == 90) {
    rot_bits = 1U;
  } else if (norm_rot == 180) {
    rot_bits = 2U;
  } else if (norm_rot == 270) {
    rot_bits = 3U;
  }
  pc.flags = rot_bits | (flip_horizontal ? 4U : 0U);

  if (src.primaries != hal::ColorPrimaries::unspecified &&
      dst.primaries != hal::ColorPrimaries::unspecified && src.primaries != dst.primaries) {
    const Mat3 m =
        mul_mat3(invert_mat3(rgb_to_xyz_mat3(dst.primaries)), rgb_to_xyz_mat3(src.primaries));
    pc.flags |= 8U;
    for (int j = 0; j < 3; ++j) {
      pc.gamut_row0[j] = static_cast<float>(m.m[0][j]);
      pc.gamut_row1[j] = static_cast<float>(m.m[1][j]);
      pc.gamut_row2[j] = static_cast<float>(m.m[2][j]);
    }
  }
  return pc;
}

}  // namespace

bool VulkanRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> VulkanRenderer::render(
    const hal::ColorConvertRequest& request, const core::VideoToken& token) {
  co_await core::schedule_on(context_.executor());

  if (!valid()) {
    co_return core::ErrorCode::not_ready;
  }
  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (!request.input.valid() || request.output_width == 0 || request.output_height == 0 ||
      request.output_width > kMaxTextureSize || request.output_height > kMaxTextureSize) {
    co_return core::ErrorCode::invalid_argument;
  }
  if (request.output_format != hal::PixelFormat::bgra8 &&
      request.output_format != hal::PixelFormat::rgba8) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto* in_storage = request.input.as<VulkanTextureStorage>();
  if (in_storage == nullptr || !supports_input(in_storage->texture.format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (in_storage->texture.color.hdr() || request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_storage = out_handle.as<VulkanTextureStorage>();
  out_storage->texture.color = request.output_color;
  out_storage->texture.completion_fence = 0;

  const std::size_t fmt_idx = request.output_format == hal::PixelFormat::rgba8 ? 1U : 0U;
  VkFramebuffer fb = ensure_framebuffer(*out_storage, impl_->rp_convert[fmt_idx]);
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

  VkDescriptorSetLayout set_layout = impl_->set_layout_1;
  VkPipelineLayout pipe_layout = impl_->layout_rgb;
  VkPipeline pipeline = impl_->pso_rgb[fmt_idx];
  std::size_t expected_planes = 1;
  if (in_storage->texture.format == hal::PixelFormat::nv12) {
    set_layout = impl_->set_layout_2;
    pipe_layout = impl_->layout_nv12;
    pipeline = impl_->pso_nv12[fmt_idx];
    expected_planes = 2;
  } else if (in_storage->texture.format == hal::PixelFormat::yuv420p) {
    set_layout = impl_->set_layout_3;
    pipe_layout = impl_->layout_yuv420p;
    pipeline = impl_->pso_yuv420p[fmt_idx];
    expected_planes = 3;
  }

  if (in_storage->plane_count < expected_planes) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkDescriptorSetAllocateInfo ds_alloc{};
  ds_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  ds_alloc.descriptorPool = slot->desc_pool;
  ds_alloc.descriptorSetCount = 1;
  ds_alloc.pSetLayouts = &set_layout;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(dev, &ds_alloc, &desc_set) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  std::array<VkDescriptorImageInfo, 3> img_infos{};
  std::array<VkWriteDescriptorSet, 3> writes{};
  for (std::size_t i = 0; i < expected_planes; ++i) {
    img_infos[i].sampler = impl_->linear_sampler;
    img_infos[i].imageView = in_storage->planes[i].view;
    img_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = desc_set;
    writes[i].dstBinding = static_cast<std::uint32_t>(i);
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[i].pImageInfo = &img_infos[i];
  }
  vkUpdateDescriptorSets(dev, static_cast<std::uint32_t>(expected_planes), writes.data(), 0,
                         nullptr);

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(slot->cmd, &begin_info) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  VkRenderPassBeginInfo rp_begin{};
  rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rp_begin.renderPass = impl_->rp_convert[fmt_idx];
  rp_begin.framebuffer = fb;
  rp_begin.renderArea.offset = {0, 0};
  rp_begin.renderArea.extent = {request.output_width, request.output_height};

  vkCmdBeginRenderPass(slot->cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport vp{};
  vp.x = 0.0F;
  vp.y = 0.0F;
  vp.width = static_cast<float>(request.output_width);
  vp.height = static_cast<float>(request.output_height);
  vp.minDepth = 0.0F;
  vp.maxDepth = 1.0F;
  vkCmdSetViewport(slot->cmd, 0, 1, &vp);

  VkRect2D scissor{};
  scissor.offset = {0, 0};
  scissor.extent = {request.output_width, request.output_height};
  vkCmdSetScissor(slot->cmd, 0, 1, &scissor);

  vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &desc_set,
                          0, nullptr);

  const ColorConvertPushConstants pc = make_color_push_constants(
      in_storage->texture.color, request.output_color, request.rotation_cw,
      request.flip_horizontal);
  vkCmdPushConstants(slot->cmd, pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
  vkCmdDraw(slot->cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(slot->cmd);

  out_storage->planes[0].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
    impl_->release_slot(slot);
    co_return core::ErrorCode::render_failed;
  }

  core::FrameRef out_frame(std::move(out_handle));

  const bool async = impl_->ctx_impl->timeline_available();
  std::shared_ptr<core::CallbackAwaiter> done;
  if (!async) {
    done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  }
  std::uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> qlock(impl_->ctx_impl->queue_mutex);
    // 同队列提交只保证执行顺序，不保证内存可见性；等"上一次分配的序号"即把此前所有
    // 提交串成一条显式依赖链（单队列下不额外序列化，已达标的值驱动直接略过）。
    const std::uint64_t wait_seq =
        std::max(request.input.sync().seq, impl_->ctx_impl->last_timeline_seq_locked());
    seq = impl_->ctx_impl->next_timeline_seq_locked();
    vkResetFences(dev, 1, &slot->fence);
    if (!impl_->ctx_impl->submit_locked(slot->cmd, slot->fence, wait_seq, seq)) {
      impl_->release_slot(slot);
      co_return core::ErrorCode::render_failed;
    }
  }

  // 输入帧与输出帧都由本次提交持有到 GPU 完成：输出缓冲在 fence 前不会被池复用。
  auto keep_alive = std::make_shared<std::pair<core::FrameRef, core::FrameRef>>(request.input,
                                                                                 out_frame);
  Impl* renderer_impl = impl_.get();
  impl_->ctx_impl->enqueue_fence(slot->fence, done,
                                 [renderer_impl, slot, keep_alive]() mutable {
                                   keep_alive.reset();
                                   renderer_impl->release_slot(slot);
                                 });

  if (async) {
    out_frame.set_sync(core::FrameSync{seq});
    out_storage->texture.completion_fence = seq;
  } else {
    // 无 timeline 能力的驱动退回同步语义，保持行为与引入异步前一致。
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), async ? seq : 0, elapsed};
}

}  // namespace mediaflow::platform::vulkan
