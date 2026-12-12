// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

// Metal Color Convert Renderer：单轨色彩归一化 Pass。
//
// 输入 NV12 / YUV420P / BGRA8 / RGBA8，在片元着色器内一次性完成
//   Range(limited/full) + YUV→RGB Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化，
// 输出 BGRA8 / RGBA8 native_texture。
// 这里的 MSL 库、采样器、PSO 与命令队列都来自 metal_renderer.mm 建立的同一份 Impl。

#include "mediaflow/platform/apple/metal_renderer_internal.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::platform::apple {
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

ColorConvertUniformsCpu make_color_uniforms(const hal::ColorInfo& src, const hal::ColorInfo& dst,
                                            int rotation_cw, bool flip_horizontal) noexcept {
  ColorConvertUniformsCpu u;
  const bool full_range = src.range == hal::ColorRange::full;
  u.y_offset = full_range ? 0.0F : (16.0F / 255.0F);
  u.y_scale = full_range ? 1.0F : (255.0F / 219.0F);
  u.chroma_scale = full_range ? 1.0F : (255.0F / 224.0F);

  switch (src.matrix) {
    case hal::MatrixCoefficients::bt601:
      u.r_v = 1.402F;
      u.g_u = -0.344136F;
      u.g_v = -0.714136F;
      u.b_u = 1.772F;
      break;
    case hal::MatrixCoefficients::bt2020_ncl:
      u.r_v = 1.4746F;
      u.g_u = -0.164553F;
      u.g_v = -0.571353F;
      u.b_u = 1.8814F;
      break;
    case hal::MatrixCoefficients::bt709:
    case hal::MatrixCoefficients::smpte2085:
    case hal::MatrixCoefficients::identity:
    case hal::MatrixCoefficients::unspecified:
    default:
      u.r_v = 1.5748F;
      u.g_u = -0.187324F;
      u.g_v = -0.468124F;
      u.b_u = 1.8556F;
      break;
  }

  const int norm_rot = ((rotation_cw % 360) + 360) % 360;
  u.rotation_cw = static_cast<std::uint32_t>(norm_rot);
  u.flip_horizontal = flip_horizontal ? 1U : 0U;

  if (src.primaries != hal::ColorPrimaries::unspecified &&
      dst.primaries != hal::ColorPrimaries::unspecified && src.primaries != dst.primaries) {
    const Mat3 m =
        mul_mat3(invert_mat3(rgb_to_xyz_mat3(dst.primaries)), rgb_to_xyz_mat3(src.primaries));
    u.apply_gamut = 1U;
    for (int j = 0; j < 3; ++j) {
      u.gamut_row0[j] = static_cast<float>(m.m[0][j]);
      u.gamut_row1[j] = static_cast<float>(m.m[1][j]);
      u.gamut_row2[j] = static_cast<float>(m.m[2][j]);
    }
  }
  return u;
}

}  // namespace

bool MetalRenderer::supports_input(hal::PixelFormat format) const noexcept {
  if (!valid()) {
    return false;
  }
  return format == hal::PixelFormat::nv12 || format == hal::PixelFormat::yuv420p ||
         format == hal::PixelFormat::bgra8 || format == hal::PixelFormat::rgba8;
}

core::Task<core::Expected<hal::RenderResult>> MetalRenderer::render(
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

  const auto* in_tex = request.input.as<hal::GpuTexture>();
  if (in_tex == nullptr || !supports_input(in_tex->format)) {
    co_return core::ErrorCode::unsupported_format;
  }
  if (in_tex->color.hdr() || request.output_color.hdr()) {
    co_return core::ErrorCode::unsupported_format;
  }

  const auto started = std::chrono::steady_clock::now();
  const hal::TextureDescriptor out_desc{hal::TextureKind::native_texture, request.output_format,
                                        request.output_width, request.output_height};
  core::BufferHandle out_handle = context_.texture_pool(out_desc).acquire();
  if (!out_handle.valid()) {
    co_return core::ErrorCode::render_failed;
  }
  auto* out_gpu = out_handle.as<hal::GpuTexture>();
  out_gpu->color = request.output_color;
  out_gpu->completion_fence = 0;

  core::FrameRef out_frame(std::move(out_handle));
  // convert 的输出恒为 native 纹理：有共享事件时提交即返回，就绪序号随帧传播。
  const bool async = context_.timeline_available();
  std::uint64_t seq = 0;
  auto done = std::make_shared<core::CallbackAwaiter>(&context_.executor());
  bool committed = false;

  @autoreleasepool {
    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)context_.native_command_queue();
    id<MTLTexture> dst_tex = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(out_frame, 0);
    if (queue == nil || dst_tex == nil) {
      co_return core::ErrorCode::render_failed;
    }

    const std::size_t fmt_idx = request.output_format == hal::PixelFormat::rgba8 ? 1U : 0U;
    id<MTLRenderPipelineState> pso = nil;
    if (in_tex->format == hal::PixelFormat::nv12) {
      pso = impl_->pso_nv12[fmt_idx];
    } else if (in_tex->format == hal::PixelFormat::yuv420p) {
      pso = impl_->pso_yuv420p[fmt_idx];
    } else {
      pso = impl_->pso_rgb[fmt_idx];
    }
    if (pso == nil) {
      co_return core::ErrorCode::render_failed;
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      co_return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      co_return core::ErrorCode::render_failed;
    }

    [enc setRenderPipelineState:pso];
    [enc setFragmentSamplerState:impl_->linear_sampler atIndex:0];

    const ColorConvertUniformsCpu uniforms =
        make_color_uniforms(in_tex->color, request.output_color, request.rotation_cw,
                            request.flip_horizontal);
    [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];

    if (in_tex->format == hal::PixelFormat::nv12) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tuv =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      if (ty == nil || tuv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tuv atIndex:1];
    } else if (in_tex->format == hal::PixelFormat::yuv420p) {
      id<MTLTexture> ty = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      id<MTLTexture> tu = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 1);
      id<MTLTexture> tv = (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 2);
      if (ty == nil || tu == nil || tv == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:ty atIndex:0];
      [enc setFragmentTexture:tu atIndex:1];
      [enc setFragmentTexture:tv atIndex:2];
    } else {
      id<MTLTexture> trgb =
          (__bridge id<MTLTexture>)MetalGpuContext::plane_texture(request.input, 0);
      if (trgb == nil) {
        [enc endEncoding];
        co_return core::ErrorCode::render_failed;
      }
      [enc setFragmentTexture:trgb atIndex:0];
    }

    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    // 输入与输出各多持一份引用直到命令缓冲完成：缓冲引用计数归零会立即归还池，
    // 若此时 GPU 仍在读写，池就会把同一纹理发给下一个使用者。
    auto held = std::make_shared<std::vector<core::FrameRef>>();
    held->push_back(request.input);
    held->push_back(out_frame);
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
      held->clear();
    }];

    if (async) {
      // 同一命令队列按 commit 顺序执行且自动跟踪资源依赖，因此只需推进时间线，
      // 不需要显式编码对上游序号的等待。
      seq = context_.next_timeline_value();
      [cmd encodeSignalEvent:(__bridge id<MTLSharedEvent>)context_.native_shared_event()
                       value:seq];
    } else {
      [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        done->complete();
      }];
    }
    [cmd commit];
    committed = true;
  }

  if (!committed) {
    co_return core::ErrorCode::render_failed;
  }
  if (async) {
    out_gpu->completion_fence = seq;
    out_frame.set_sync(core::FrameSync{seq});
  } else {
    co_await *done;
  }

  if (token.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  co_return hal::RenderResult{std::move(out_frame), seq, elapsed};
}

}  // namespace mediaflow::platform::apple
