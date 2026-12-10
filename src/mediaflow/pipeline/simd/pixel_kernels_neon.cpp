// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/simd/pixel_kernels_internal.hpp"

#include <arm_neon.h>

#include <cstddef>
#include <cstdint>

namespace mediaflow::pipeline::simd::detail {
namespace {

// ARM64 NEON：每次处理 2 行 × 16 像素（共 32 像素），两行共享同一份 U/V 色度加载与乘法，
// 配合 vst4q_u8 单指令交错写出 16 个 RGBA/BGRA 像素。
template <bool kNv12, bool kBgra>
void yuv420_to_rgb32_neon_impl(const YuvToRgbParams& p) noexcept {
  const IntMatrixQ13& m = p.matrix;
  const uint8x8_t kYOff = vdup_n_u8(m.y_offset);
  const uint8x8_t kUVZero = vdup_n_u8(128);
  const int16x8_t kYS = vdupq_n_s16(m.y_scale);
  const int16x8_t kRV = vdupq_n_s16(m.r_v);
  const int16x8_t kGU = vdupq_n_s16(m.g_u);
  const int16x8_t kGV = vdupq_n_s16(m.g_v);
  const int16x8_t kBU = vdupq_n_s16(m.b_u);
  const int16x4_t kYS_lo = vget_low_s16(kYS);
  const int16x4_t kRV_lo = vget_low_s16(kRV);
  const int16x4_t kGU_lo = vget_low_s16(kGU);
  const int16x4_t kGV_lo = vget_low_s16(kGV);
  const int16x4_t kBU_lo = vget_low_s16(kBU);
  const uint8x16_t kAlpha = vdupq_n_u8(255);

  auto emit_16_pixels = [&](const std::uint8_t* y_ptr, std::uint8_t* out_ptr, int32x4_t rv0,
                            int32x4_t rv1, int32x4_t rv2, int32x4_t rv3, int32x4_t guv0,
                            int32x4_t guv1, int32x4_t guv2, int32x4_t guv3, int32x4_t bu0,
                            int32x4_t bu1, int32x4_t bu2, int32x4_t bu3) noexcept {
    const uint8x16_t y16 = vld1q_u8(y_ptr);
    const int16x8_t yd_lo = vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(y16), kYOff));
    const int16x8_t yd_hi = vreinterpretq_s16_u16(vsubl_u8(vget_high_u8(y16), kYOff));

    const int32x4_t y0 = vmull_s16(vget_low_s16(yd_lo), kYS_lo);
    const int32x4_t y1 = vmull_high_s16(yd_lo, kYS);
    const int32x4_t y2 = vmull_s16(vget_low_s16(yd_hi), kYS_lo);
    const int32x4_t y3 = vmull_high_s16(yd_hi, kYS);

    const int16x8_t r01 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y0, rv0), 13),
                                       vrshrn_n_s32(vaddq_s32(y1, rv1), 13));
    const int16x8_t r23 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y2, rv2), 13),
                                       vrshrn_n_s32(vaddq_s32(y3, rv3), 13));
    const uint8x16_t r_u8 = vcombine_u8(vqmovun_s16(r01), vqmovun_s16(r23));

    const int16x8_t g01 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y0, guv0), 13),
                                       vrshrn_n_s32(vaddq_s32(y1, guv1), 13));
    const int16x8_t g23 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y2, guv2), 13),
                                       vrshrn_n_s32(vaddq_s32(y3, guv3), 13));
    const uint8x16_t g_u8 = vcombine_u8(vqmovun_s16(g01), vqmovun_s16(g23));

    const int16x8_t b01 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y0, bu0), 13),
                                       vrshrn_n_s32(vaddq_s32(y1, bu1), 13));
    const int16x8_t b23 = vcombine_s16(vrshrn_n_s32(vaddq_s32(y2, bu2), 13),
                                       vrshrn_n_s32(vaddq_s32(y3, bu3), 13));
    const uint8x16_t b_u8 = vcombine_u8(vqmovun_s16(b01), vqmovun_s16(b23));

    uint8x16x4_t packed;
    if constexpr (kBgra) {
      packed.val[0] = b_u8;
      packed.val[1] = g_u8;
      packed.val[2] = r_u8;
      packed.val[3] = kAlpha;
    } else {
      packed.val[0] = r_u8;
      packed.val[1] = g_u8;
      packed.val[2] = b_u8;
      packed.val[3] = kAlpha;
    }
    vst4q_u8(out_ptr, packed);
  };

  std::size_t y = 0;
  for (; y + 1 < p.height; y += 2) {
    const std::uint8_t* y_row0 = p.y_plane + y * p.y_stride;
    const std::uint8_t* y_row1 = y_row0 + p.y_stride;
    const std::uint8_t* u_row = p.u_plane + (y / 2) * p.u_stride;
    const std::uint8_t* v_row = kNv12 ? nullptr : (p.v_plane + (y / 2) * p.v_stride);
    std::uint8_t* out_row0 = p.dst + y * p.dst_stride;
    std::uint8_t* out_row1 = out_row0 + p.dst_stride;

    std::size_t x = 0;
    for (; x + 16 <= p.width; x += 16) {
      uint8x8_t u8;
      uint8x8_t v8;
      if constexpr (kNv12) {
        const uint8x8x2_t uv = vld2_u8(u_row + x);
        u8 = uv.val[0];
        v8 = uv.val[1];
      } else {
        u8 = vld1_u8(u_row + x / 2);
        v8 = vld1_u8(v_row + x / 2);
      }
      const int16x8_t ud = vreinterpretq_s16_u16(vsubl_u8(u8, kUVZero));
      const int16x8_t vd = vreinterpretq_s16_u16(vsubl_u8(v8, kUVZero));

      const int32x4_t rv_lo = vmull_s16(vget_low_s16(vd), kRV_lo);
      const int32x4_t rv_hi = vmull_high_s16(vd, kRV);
      const int32x4_t guv_lo =
          vmlal_s16(vmull_s16(vget_low_s16(ud), kGU_lo), vget_low_s16(vd), kGV_lo);
      const int32x4_t guv_hi = vmlal_high_s16(vmull_high_s16(ud, kGU), vd, kGV);
      const int32x4_t bu_lo = vmull_s16(vget_low_s16(ud), kBU_lo);
      const int32x4_t bu_hi = vmull_high_s16(ud, kBU);

      const int32x4_t rv0 = vzip1q_s32(rv_lo, rv_lo);
      const int32x4_t rv1 = vzip2q_s32(rv_lo, rv_lo);
      const int32x4_t rv2 = vzip1q_s32(rv_hi, rv_hi);
      const int32x4_t rv3 = vzip2q_s32(rv_hi, rv_hi);

      const int32x4_t guv0 = vzip1q_s32(guv_lo, guv_lo);
      const int32x4_t guv1 = vzip2q_s32(guv_lo, guv_lo);
      const int32x4_t guv2 = vzip1q_s32(guv_hi, guv_hi);
      const int32x4_t guv3 = vzip2q_s32(guv_hi, guv_hi);

      const int32x4_t bu0 = vzip1q_s32(bu_lo, bu_lo);
      const int32x4_t bu1 = vzip2q_s32(bu_lo, bu_lo);
      const int32x4_t bu2 = vzip1q_s32(bu_hi, bu_hi);
      const int32x4_t bu3 = vzip2q_s32(bu_hi, bu_hi);

      emit_16_pixels(y_row0 + x, out_row0 + x * 4, rv0, rv1, rv2, rv3, guv0, guv1, guv2, guv3,
                     bu0, bu1, bu2, bu3);
      emit_16_pixels(y_row1 + x, out_row1 + x * 4, rv0, rv1, rv2, rv3, guv0, guv1, guv2, guv3,
                     bu0, bu1, bu2, bu3);
    }

    if (x < p.width) {
      convert_row_scalar_tail(y_row0, u_row, v_row, out_row0, x, p.width, m, kNv12, kBgra);
      convert_row_scalar_tail(y_row1, u_row, v_row, out_row1, x, p.width, m, kNv12, kBgra);
    }
  }

  if (y < p.height) {
    const std::uint8_t* y_row = p.y_plane + y * p.y_stride;
    const std::uint8_t* u_row = p.u_plane + (y / 2) * p.u_stride;
    const std::uint8_t* v_row = kNv12 ? nullptr : (p.v_plane + (y / 2) * p.v_stride);
    std::uint8_t* out_row = p.dst + y * p.dst_stride;
    convert_row_scalar_tail(y_row, u_row, v_row, out_row, 0, p.width, m, kNv12, kBgra);
  }
}

}  // namespace

void yuv420_to_rgb32_neon(const YuvToRgbParams& p) noexcept {
  if (p.width < 16 || p.height < 2) {
    yuv420_to_rgb32_scalar(p);
    return;
  }
  if (p.nv12) {
    if (p.dst_bgra) {
      yuv420_to_rgb32_neon_impl<true, true>(p);
    } else {
      yuv420_to_rgb32_neon_impl<true, false>(p);
    }
  } else {
    if (p.dst_bgra) {
      yuv420_to_rgb32_neon_impl<false, true>(p);
    } else {
      yuv420_to_rgb32_neon_impl<false, false>(p);
    }
  }
}

void blit_row_1to1_source_over_neon(std::uint8_t* dst, const std::uint8_t* src,
                                    std::size_t pixel_count, bool source_is_rgba,
                                    bool dst_is_black) noexcept {
  const uint8x16_t kSwapRb = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  std::size_t x = 0;
  for (; x + 16 <= pixel_count; x += 16) {
    const uint8x16_t p0 = vld1q_u8(src + x * 4);
    const uint8x16_t p1 = vld1q_u8(src + (x + 4) * 4);
    const uint8x16_t p2 = vld1q_u8(src + (x + 8) * 4);
    const uint8x16_t p3 = vld1q_u8(src + (x + 12) * 4);
    const uint32x4_t all_and = vandq_u32(
        vandq_u32(vreinterpretq_u32_u8(p0), vreinterpretq_u32_u8(p1)),
        vandq_u32(vreinterpretq_u32_u8(p2), vreinterpretq_u32_u8(p3)));
    if (vminvq_u32(all_and) >= 0xFF000000U) {
      if (source_is_rgba) {
        vst1q_u8(dst + x * 4, vqtbl1q_u8(p0, kSwapRb));
        vst1q_u8(dst + (x + 4) * 4, vqtbl1q_u8(p1, kSwapRb));
        vst1q_u8(dst + (x + 8) * 4, vqtbl1q_u8(p2, kSwapRb));
        vst1q_u8(dst + (x + 12) * 4, vqtbl1q_u8(p3, kSwapRb));
      } else {
        vst1q_u8(dst + x * 4, p0);
        vst1q_u8(dst + (x + 4) * 4, p1);
        vst1q_u8(dst + (x + 8) * 4, p2);
        vst1q_u8(dst + (x + 12) * 4, p3);
      }
    } else {
      for (std::size_t i = 0; i < 16; ++i) {
        blend_pixel_bgra(dst + (x + i) * 4, src + (x + i) * 4, source_is_rgba, 255U,
                         hal::BlendMode::source_over, dst_is_black);
      }
    }
  }
  if (x < pixel_count) {
    blit_row_1to1_source_over_scalar(dst + x * 4, src + x * 4, pixel_count - x, source_is_rgba,
                                     dst_is_black);
  }
}

}  // namespace mediaflow::pipeline::simd::detail
