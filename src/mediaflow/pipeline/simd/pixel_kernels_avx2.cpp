// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/simd/pixel_kernels_internal.hpp"

#include <immintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mediaflow::pipeline::simd::detail {
namespace {

inline __m128i load_u32_portable(const void* ptr) noexcept {
  std::int32_t value = 0;
  std::memcpy(&value, ptr, sizeof(value));
  return _mm_cvtsi32_si128(value);
}

// x86_64 AVX2（本文件由 CMake 独立赋予 /arch:AVX2 或 -mavx2 编译选项，同时兼容 MSVC 与 GCC/Clang）：
// 每次处理 8 像素，使用 packus + unpack 向量打包写出 32 字节。
template <bool kNv12, bool kBgra>
void yuv420_to_rgb32_avx2_impl(const YuvToRgbParams& p) noexcept {
  const IntMatrixQ13& m = p.matrix;
  const __m256i kYS = _mm256_set1_epi32(m.y_scale);
  const __m256i kRV = _mm256_set1_epi32(m.r_v);
  const __m256i kGU = _mm256_set1_epi32(m.g_u);
  const __m256i kGV = _mm256_set1_epi32(m.g_v);
  const __m256i kBU = _mm256_set1_epi32(m.b_u);
  const __m256i kYOffset = _mm256_set1_epi32(m.y_offset);
  const __m256i kUVZero = _mm256_set1_epi32(128);
  const __m256i kRound = _mm256_set1_epi32(4096);
  const __m256i kAlpha = _mm256_set1_epi32(255);
  const __m128i kNv12UShuffle =
      _mm_setr_epi8(0, -1, 2, -1, 4, -1, 6, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i kNv12VShuffle =
      _mm_setr_epi8(1, -1, 3, -1, 5, -1, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1);

  for (std::size_t y = 0; y < p.height; ++y) {
    const std::uint8_t* y_row = p.y_plane + y * p.y_stride;
    const std::uint8_t* u_row = p.u_plane + (y / 2) * p.u_stride;
    const std::uint8_t* v_row = kNv12 ? nullptr : (p.v_plane + (y / 2) * p.v_stride);
    std::uint8_t* out_row = p.dst + y * p.dst_stride;

    std::size_t x = 0;
    for (; x + 8 <= p.width; x += 8) {
      const __m128i y8_bytes = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y_row + x));
      const __m256i y8 = _mm256_cvtepu8_epi32(y8_bytes);
      const __m256i yd = _mm256_sub_epi32(y8, kYOffset);
      const __m256i yt = _mm256_add_epi32(_mm256_mullo_epi32(yd, kYS), kRound);

      __m128i u8_words;
      __m128i v8_words;
      if constexpr (kNv12) {
        const __m128i uv8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(u_row + x));
        u8_words = _mm_shuffle_epi8(uv8, kNv12UShuffle);
        v8_words = _mm_shuffle_epi8(uv8, kNv12VShuffle);
      } else {
        const __m128i u4 = load_u32_portable(u_row + x / 2);
        const __m128i v4 = load_u32_portable(v_row + x / 2);
        u8_words = _mm_cvtepu8_epi16(u4);
        v8_words = _mm_cvtepu8_epi16(v4);
      }
      const __m256i u8 = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(u8_words, u8_words));
      const __m256i v8 = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(v8_words, v8_words));
      const __m256i ud = _mm256_sub_epi32(u8, kUVZero);
      const __m256i vd = _mm256_sub_epi32(v8, kUVZero);

      const __m256i r = _mm256_srai_epi32(_mm256_add_epi32(yt, _mm256_mullo_epi32(vd, kRV)), 13);
      const __m256i g = _mm256_srai_epi32(
          _mm256_add_epi32(_mm256_add_epi32(yt, _mm256_mullo_epi32(ud, kGU)),
                           _mm256_mullo_epi32(vd, kGV)),
          13);
      const __m256i b = _mm256_srai_epi32(_mm256_add_epi32(yt, _mm256_mullo_epi32(ud, kBU)), 13);

      const __m256i c0 = kBgra ? b : r;
      const __m256i c2 = kBgra ? r : b;
      const __m256i c0_c1_16 = _mm256_packus_epi32(c0, g);
      const __m256i c2_a_16 = _mm256_packus_epi32(c2, kAlpha);
      const __m256i c0_c1_8 = _mm256_packus_epi16(c0_c1_16, c0_c1_16);
      const __m256i c2_a_8 = _mm256_packus_epi16(c2_a_16, c2_a_16);

      const __m256i c0_g_interleaved =
          _mm256_unpacklo_epi8(c0_c1_8, _mm256_srli_epi64(c0_c1_8, 32));
      const __m256i c2_a_interleaved =
          _mm256_unpacklo_epi8(c2_a_8, _mm256_srli_epi64(c2_a_8, 32));
      const __m256i pixels = _mm256_unpacklo_epi16(c0_g_interleaved, c2_a_interleaved);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_row + x * 4), pixels);
    }

    if (x < p.width) {
      convert_row_scalar_tail(y_row, u_row, v_row, out_row, x, p.width, m, kNv12, kBgra);
    }
  }
}

}  // namespace

void yuv420_to_rgb32_avx2(const YuvToRgbParams& p) noexcept {
  if (p.width < 8) {
    yuv420_to_rgb32_scalar(p);
    return;
  }
  if (p.nv12) {
    if (p.dst_bgra) {
      yuv420_to_rgb32_avx2_impl<true, true>(p);
    } else {
      yuv420_to_rgb32_avx2_impl<true, false>(p);
    }
  } else {
    if (p.dst_bgra) {
      yuv420_to_rgb32_avx2_impl<false, true>(p);
    } else {
      yuv420_to_rgb32_avx2_impl<false, false>(p);
    }
  }
}

void blit_row_1to1_source_over_avx2(std::uint8_t* dst, const std::uint8_t* src,
                                    std::size_t pixel_count, bool source_is_rgba,
                                    bool dst_is_black) noexcept {
  const __m256i kAlphaMask = _mm256_set1_epi32(static_cast<int>(0xFF000000U));
  const __m256i kSwapRb = _mm256_setr_epi8(
      2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
      2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  std::size_t x = 0;
  for (; x + 8 <= pixel_count; x += 8) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x * 4));
    const __m256i alpha_eq = _mm256_cmpeq_epi32(_mm256_and_si256(v, kAlphaMask), kAlphaMask);
    if (_mm256_movemask_epi8(alpha_eq) == -1) {
      const __m256i out = source_is_rgba ? _mm256_shuffle_epi8(v, kSwapRb) : v;
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x * 4), out);
    } else {
      for (std::size_t i = 0; i < 8; ++i) {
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
