// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/simd/pixel_kernels_internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace mediaflow::pipeline::simd {
namespace {

// 精确整数除以 255（含四舍五入）：对所有 v ∈ [0, 65535] 与 (v + 127) / 255 完全一致。
inline std::uint32_t div255_round(std::uint32_t v) noexcept {
  v += 128U;
  return (v + (v >> 8)) >> 8;
}

template <bool kBgra>
inline void write_rgb_pixel(std::uint8_t* out, std::int32_t r, std::int32_t g,
                            std::int32_t b) noexcept {
  const auto rb = static_cast<std::uint8_t>(std::clamp(r, 0, 255));
  const auto gb = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
  const auto bb = static_cast<std::uint8_t>(std::clamp(b, 0, 255));
  if constexpr (kBgra) {
    out[0] = bb;
    out[1] = gb;
    out[2] = rb;
  } else {
    out[0] = rb;
    out[1] = gb;
    out[2] = bb;
  }
  out[3] = 255U;
}

template <bool kNv12, bool kBgra>
void convert_row_tail_impl(const std::uint8_t* y_row, const std::uint8_t* u_row,
                           const std::uint8_t* v_row, std::uint8_t* out_row, std::size_t x_begin,
                           std::size_t width, const IntMatrixQ13& m) noexcept {
  if constexpr (kNv12) {
    (void)v_row;
  }
  const std::int32_t y_off = static_cast<std::int32_t>(m.y_offset);
  const std::int32_t y_scale = static_cast<std::int32_t>(m.y_scale);
  const std::int32_t r_v = static_cast<std::int32_t>(m.r_v);
  const std::int32_t g_u = static_cast<std::int32_t>(m.g_u);
  const std::int32_t g_v = static_cast<std::int32_t>(m.g_v);
  const std::int32_t b_u = static_cast<std::int32_t>(m.b_u);

  for (std::size_t x = x_begin; x < width; ++x) {
    const std::int32_t yd = static_cast<std::int32_t>(y_row[x]) - y_off;
    std::int32_t ud = 0;
    std::int32_t vd = 0;
    if constexpr (kNv12) {
      const std::size_t uv_idx = (x / 2) * 2;
      ud = static_cast<std::int32_t>(u_row[uv_idx]) - 128;
      vd = static_cast<std::int32_t>(u_row[uv_idx + 1]) - 128;
    } else {
      const std::size_t c_idx = x / 2;
      ud = static_cast<std::int32_t>(u_row[c_idx]) - 128;
      vd = static_cast<std::int32_t>(v_row[c_idx]) - 128;
    }
    const std::int32_t yt = yd * y_scale + 4096;
    const std::int32_t r = (yt + vd * r_v) >> 13;
    const std::int32_t g = (yt + ud * g_u + vd * g_v) >> 13;
    const std::int32_t b = (yt + ud * b_u) >> 13;
    write_rgb_pixel<kBgra>(out_row + x * 4, r, g, b);
  }
}

}  // namespace

void blend_pixel_bgra(std::uint8_t* dst, const std::uint8_t* src, bool source_is_rgba,
                      std::uint32_t opacity_u8, hal::BlendMode mode, bool dst_is_black) noexcept {
  const std::uint32_t sb = source_is_rgba ? src[2] : src[0];
  const std::uint32_t sg = src[1];
  const std::uint32_t sr = source_is_rgba ? src[0] : src[2];
  const std::uint32_t sa = opacity_u8 == 255U
                               ? static_cast<std::uint32_t>(src[3])
                               : div255_round(static_cast<std::uint32_t>(src[3]) * opacity_u8);

  if (mode == hal::BlendMode::source_over && sa == 255U) {
    dst[0] = static_cast<std::uint8_t>(sb);
    dst[1] = static_cast<std::uint8_t>(sg);
    dst[2] = static_cast<std::uint8_t>(sr);
    dst[3] = 255U;
    return;
  }

  const std::uint32_t db = dst_is_black ? 0U : static_cast<std::uint32_t>(dst[0]);
  const std::uint32_t dg = dst_is_black ? 0U : static_cast<std::uint32_t>(dst[1]);
  const std::uint32_t dr = dst_is_black ? 0U : static_cast<std::uint32_t>(dst[2]);
  const std::uint32_t inv = 255U - sa;

  std::uint32_t ob = 0;
  std::uint32_t og = 0;
  std::uint32_t or_ = 0;
  switch (mode) {
    case hal::BlendMode::add:
      ob = std::min<std::uint32_t>(255U, db + div255_round(sb * sa));
      og = std::min<std::uint32_t>(255U, dg + div255_round(sg * sa));
      or_ = std::min<std::uint32_t>(255U, dr + div255_round(sr * sa));
      break;
    case hal::BlendMode::multiply: {
      const std::uint32_t mb = div255_round(db * sb);
      const std::uint32_t mg = div255_round(dg * sg);
      const std::uint32_t mr = div255_round(dr * sr);
      ob = div255_round(mb * sa + db * inv);
      og = div255_round(mg * sa + dg * inv);
      or_ = div255_round(mr * sa + dr * inv);
      break;
    }
    case hal::BlendMode::source_over:
    default:
      ob = div255_round(sb * sa + db * inv);
      og = div255_round(sg * sa + dg * inv);
      or_ = div255_round(sr * sa + dr * inv);
      break;
  }
  dst[0] = static_cast<std::uint8_t>(ob);
  dst[1] = static_cast<std::uint8_t>(og);
  dst[2] = static_cast<std::uint8_t>(or_);
  dst[3] = 255U;
}

namespace detail {

void convert_row_scalar_tail(const std::uint8_t* y_row, const std::uint8_t* u_row,
                             const std::uint8_t* v_row, std::uint8_t* out_row,
                             std::size_t x_begin, std::size_t width, const IntMatrixQ13& matrix,
                             bool nv12, bool dst_bgra) noexcept {
  if (nv12) {
    if (dst_bgra) {
      convert_row_tail_impl<true, true>(y_row, u_row, v_row, out_row, x_begin, width, matrix);
    } else {
      convert_row_tail_impl<true, false>(y_row, u_row, v_row, out_row, x_begin, width, matrix);
    }
  } else {
    if (dst_bgra) {
      convert_row_tail_impl<false, true>(y_row, u_row, v_row, out_row, x_begin, width, matrix);
    } else {
      convert_row_tail_impl<false, false>(y_row, u_row, v_row, out_row, x_begin, width, matrix);
    }
  }
}

void yuv420_to_rgb32_scalar(const YuvToRgbParams& p) noexcept {
  for (std::size_t y = 0; y < p.height; ++y) {
    const std::uint8_t* y_row = p.y_plane + y * p.y_stride;
    const std::uint8_t* u_row = p.u_plane + (y / 2) * p.u_stride;
    const std::uint8_t* v_row = p.nv12 ? nullptr : (p.v_plane + (y / 2) * p.v_stride);
    std::uint8_t* out_row = p.dst + y * p.dst_stride;
    convert_row_scalar_tail(y_row, u_row, v_row, out_row, 0, p.width, p.matrix, p.nv12,
                            p.dst_bgra);
  }
}

void blit_row_1to1_source_over_scalar(std::uint8_t* dst, const std::uint8_t* src,
                                      std::size_t pixel_count, bool source_is_rgba,
                                      bool dst_is_black) noexcept {
  for (std::size_t x = 0; x < pixel_count; ++x) {
    blend_pixel_bgra(dst + x * 4, src + x * 4, source_is_rgba, 255U, hal::BlendMode::source_over,
                     dst_is_black);
  }
}

}  // namespace detail
}  // namespace mediaflow::pipeline::simd
