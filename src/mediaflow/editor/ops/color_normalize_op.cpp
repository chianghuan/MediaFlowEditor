// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {
namespace {

std::uint8_t clamp_u8_i32(std::int32_t v) noexcept {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<std::uint8_t>(v);
}

void convert_planar_yuv_to_bgra_scalar(const std::uint8_t* src, std::uint32_t width,
                                       std::uint32_t height, pipeline::PixelLayout layout,
                                       const pipeline::simd::IntMatrixQ13& m,
                                       std::uint8_t* dst) noexcept {
  const std::size_t y_size = static_cast<std::size_t>(width) * height;
  const std::uint32_t cw =
      (layout == pipeline::PixelLayout::yuv444p) ? width : (width + 1U) / 2U;
  const std::uint32_t ch =
      (layout == pipeline::PixelLayout::yuv420p) ? (height + 1U) / 2U : height;
  const std::uint8_t* y_plane = src;
  const std::uint8_t* u_plane = src + y_size;
  const std::uint8_t* v_plane = u_plane + static_cast<std::size_t>(cw) * ch;
  const bool half_x = (layout != pipeline::PixelLayout::yuv444p);
  const bool half_y = (layout == pipeline::PixelLayout::yuv420p);

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint32_t cy = half_y ? (y >> 1U) : y;
    const std::uint8_t* y_row = y_plane + static_cast<std::size_t>(y) * width;
    const std::uint8_t* u_row = u_plane + static_cast<std::size_t>(cy) * cw;
    const std::uint8_t* v_row = v_plane + static_cast<std::size_t>(cy) * cw;
    std::uint8_t* out_row = dst + static_cast<std::size_t>(y) * width * 4U;
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint32_t cx = half_x ? (x >> 1U) : x;
      const std::int32_t yd = static_cast<std::int32_t>(y_row[x]) - m.y_offset;
      const std::int32_t ud = static_cast<std::int32_t>(u_row[cx]) - 128;
      const std::int32_t vd = static_cast<std::int32_t>(v_row[cx]) - 128;
      const std::int32_t r = (yd * m.y_scale + vd * m.r_v + 4096) >> 13;
      const std::int32_t g = (yd * m.y_scale + ud * m.g_u + vd * m.g_v + 4096) >> 13;
      const std::int32_t b = (yd * m.y_scale + ud * m.b_u + 4096) >> 13;
      out_row[x * 4U + 0] = clamp_u8_i32(b);
      out_row[x * 4U + 1] = clamp_u8_i32(g);
      out_row[x * 4U + 2] = clamp_u8_i32(r);
      out_row[x * 4U + 3] = 255U;
    }
  }
}

// SAR 缩放 + 水平翻转 + 顺时针旋转，一次性输出到目标 BGRA8 缓冲。
void transform_bgra_cpu(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                        double scale_x, double scale_y, bool flip_h, int rotation_cw,
                        std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h) noexcept {
  const auto mid_w = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(src_w * scale_x))));
  const auto mid_h = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(src_h * scale_y))));
  const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(src);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      std::uint32_t mx = dx;
      std::uint32_t my = dy;
      switch (rotation_cw) {
        case 90:
          mx = dy;
          my = mid_h - 1U - dx;
          break;
        case 180:
          mx = mid_w - 1U - dx;
          my = mid_h - 1U - dy;
          break;
        case 270:
          mx = mid_w - 1U - dy;
          my = dx;
          break;
        default:
          break;
      }
      if (flip_h) {
        mx = mid_w - 1U - mx;
      }
      const std::uint32_t sx =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(mx / scale_x), src_w - 1U);
      const std::uint32_t sy =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(my / scale_y), src_h - 1U);
      dst_u32[static_cast<std::size_t>(dy) * dst_w + dx] =
          src_u32[static_cast<std::size_t>(sy) * src_w + sx];
    }
  }
}

pipeline::simd::IntMatrixQ13 select_yuv_matrix(const hal::ColorInfo& color) noexcept {
  const bool full = color.range == hal::ColorRange::full;
  const bool bt601 = color.matrix == hal::MatrixCoefficients::bt601;
  pipeline::simd::IntMatrixQ13 m{};
  if (full) {
    m.y_offset = 0;
    m.y_scale = 8192;
    if (bt601) {
      m.r_v = 11485;
      m.g_u = -2819;
      m.g_v = -5850;
      m.b_u = 14516;
    } else {
      m.r_v = 12901;
      m.g_u = -1535;
      m.g_v = -3835;
      m.b_u = 15201;
    }
  } else {
    m.y_offset = 16;
    m.y_scale = 9539;
    if (bt601) {
      m.r_v = 13074;
      m.g_u = -3209;
      m.g_v = -6660;
      m.b_u = 16525;
    } else {
      m.r_v = 14686;
      m.g_u = -1747;
      m.g_v = -4365;
      m.b_u = 17305;
    }
  }
  return m;
}

}  // namespace

// ColorNormalizeOp：把解码帧统一到 BGRA8 / BT.709 工作色彩空间，并完成 SAR 缩放与朝向修正。
// GPU 直接支持输入格式时零回读；否则走 CPU SIMD/标量路径，必要时再上传回 GPU。
core::Task<core::NodeOutputs> eval_color_normalize(OpContext& ctx, const core::ColorNormalizeOp&,
                                                   std::span<const core::EvaluatedInput> inputs,
                                                   const core::VideoToken& token) {
  if (inputs.empty() || inputs[0].status != core::ExecStatus::ok || !inputs[0].frame.valid()) {
    co_return inputs.empty()
        ? core::NodeOutputs::missing()
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }
  const auto* pkt = inputs[0].frame.as<DynamicDecodedPacket>();
  if (pkt == nullptr || !pkt->raw_frame.valid() || pkt->width == 0 || pkt->height == 0) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  const auto mid_w = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(pkt->width * pkt->sar_scale_x))));
  const auto mid_h = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(pkt->height * pkt->sar_scale_y))));
  const bool swap_wh = (pkt->rotation_cw == 90 || pkt->rotation_cw == 270);
  const std::uint32_t out_w = swap_wh ? mid_h : mid_w;
  const std::uint32_t out_h = swap_wh ? mid_w : mid_h;
  const bool needs_transform =
      pkt->rotation_cw != 0 || pkt->flip_horizontal || std::abs(pkt->sar_scale_x - 1.0) > 1e-4 ||
      std::abs(pkt->sar_scale_y - 1.0) > 1e-4;

  hal::IColorConvertRenderer* color_renderer = ctx.renderer.color_convert_renderer();
  const std::optional<hal::PixelFormat> gpu_fmt = hal_pixel_format_from_layout(pkt->layout);
  if (color_renderer != nullptr && gpu_fmt.has_value() && color_renderer->supports_input(*gpu_fmt)) {
    hal::ExternalTexture ext;
    ext.native_handle = pkt->raw_frame.payload();
    ext.kind = pkt->kind;
    ext.format = *gpu_fmt;
    ext.width = pkt->width;
    ext.height = pkt->height;
    ext.color = pkt->color;
    ext.owner = pkt->raw_frame;
    auto imported = ctx.renderer.context().import_texture(ext);
    if (!imported) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    hal::ColorConvertRequest req;
    req.input = std::move(imported.value().frame);
    req.output_width = out_w;
    req.output_height = out_h;
    req.output_format = hal::PixelFormat::bgra8;
    req.output_color = kWorkingColor;
    req.rotation_cw = pkt->rotation_cw;
    req.flip_horizontal = pkt->flip_horizontal;
    auto converted = co_await color_renderer->render(req, token);
    if (!converted) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    co_return core::NodeOutputs::single(std::move(converted.value().frame));
  }

  // CPU SIMD / 标量归一化兜底（支持 YUV420P / NV12 / YUV422P / YUV444P / BGRA8 / RGBA8）。
  core::BufferHandle dst_h = ctx.cpu_bgra_pool(pkt->width, pkt->height).acquire();
  if (!dst_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* dst_storage = dst_h.as<CpuTextureStorage>();
  const auto* src_bytes = static_cast<const std::uint8_t*>(pkt->raw_frame.payload());
  if (pkt->layout == pipeline::PixelLayout::yuv420p || pkt->layout == pipeline::PixelLayout::nv12) {
    const std::size_t y_size = static_cast<std::size_t>(pkt->width) * pkt->height;
    const std::size_t cw = (pkt->width + 1U) / 2U;
    const std::size_t ch = (pkt->height + 1U) / 2U;
    pipeline::simd::YuvToRgbParams p{};
    p.y_plane = src_bytes;
    p.y_stride = pkt->width;
    p.nv12 = (pkt->layout == pipeline::PixelLayout::nv12);
    if (p.nv12) {
      p.u_plane = src_bytes + y_size;
      p.u_stride = cw * 2U;
    } else {
      p.u_plane = src_bytes + y_size;
      p.u_stride = cw;
      p.v_plane = src_bytes + y_size + cw * ch;
      p.v_stride = cw;
    }
    p.dst = dst_storage->pixels.data();
    p.dst_stride = static_cast<std::size_t>(pkt->width) * 4U;
    p.width = pkt->width;
    p.height = pkt->height;
    p.matrix = select_yuv_matrix(pkt->color);
    p.dst_bgra = true;
    pipeline::simd::yuv420_to_rgb32(p);
  } else if (pkt->layout == pipeline::PixelLayout::yuv422p ||
             pkt->layout == pipeline::PixelLayout::yuv444p) {
    convert_planar_yuv_to_bgra_scalar(src_bytes, pkt->width, pkt->height, pkt->layout,
                                      select_yuv_matrix(pkt->color), dst_storage->pixels.data());
  } else if (pkt->layout == pipeline::PixelLayout::bgra8) {
    std::memcpy(dst_storage->pixels.data(), src_bytes, dst_storage->pixels.size());
  } else if (pkt->layout == pipeline::PixelLayout::rgba8) {
    const std::size_t n = static_cast<std::size_t>(pkt->width) * pkt->height;
    for (std::size_t i = 0; i < n; ++i) {
      dst_storage->pixels[i * 4 + 0] = src_bytes[i * 4 + 2];
      dst_storage->pixels[i * 4 + 1] = src_bytes[i * 4 + 1];
      dst_storage->pixels[i * 4 + 2] = src_bytes[i * 4 + 0];
      dst_storage->pixels[i * 4 + 3] = src_bytes[i * 4 + 3];
    }
  } else {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  core::FrameRef result_frame(std::move(dst_h));
  if (needs_transform) {
    core::BufferHandle xf_h = ctx.cpu_bgra_pool(out_w, out_h).acquire();
    if (!xf_h.valid()) {
      co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
    }
    auto* xf_storage = xf_h.as<CpuTextureStorage>();
    const auto* pre = result_frame.as<CpuTextureStorage>();
    transform_bgra_cpu(pre->pixels.data(), pkt->width, pkt->height, pkt->sar_scale_x,
                       pkt->sar_scale_y, pkt->flip_horizontal, pkt->rotation_cw,
                       xf_storage->pixels.data(), out_w, out_h);
    result_frame = core::FrameRef(std::move(xf_h));
  }

  // 若当前挂载了 GPU 渲染器但输入是 GPU 不直接支持的格式（如 yuv444p），
  // 将 CPU 归一化后的 BGRA8 帧上传为 GPU native_texture，保证后续合成全链路零回读。
  if (color_renderer != nullptr) {
    const auto* cpu_tex = result_frame.as<CpuTextureStorage>();
    hal::ExternalTexture ext;
    ext.native_handle = cpu_tex->pixels.data();
    ext.kind = hal::TextureKind::cpu_buffer;
    ext.format = hal::PixelFormat::bgra8;
    ext.width = out_w;
    ext.height = out_h;
    ext.color = kWorkingColor;
    ext.owner = result_frame;
    auto imported = ctx.renderer.context().import_texture(ext);
    if (imported) {
      co_return core::NodeOutputs::single(std::move(imported.value().frame));
    }
  }
  co_return core::NodeOutputs::single(std::move(result_frame));
}

}  // namespace mediaflow::editor
