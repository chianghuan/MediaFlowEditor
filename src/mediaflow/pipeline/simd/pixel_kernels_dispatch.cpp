// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/simd/pixel_kernels_internal.hpp"

#if defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2) && defined(_MSC_VER)
#include <immintrin.h>
#include <intrin.h>
#endif

namespace mediaflow::pipeline::simd {
namespace {

#if defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2)
bool detect_avx2() noexcept {
#if defined(_MSC_VER)
  int cpu_info[4] = {};
  __cpuid(cpu_info, 0);
  if (cpu_info[0] < 7) {
    return false;
  }
  __cpuid(cpu_info, 1);
  const bool osxsave = (cpu_info[2] & (1 << 27)) != 0;
  const bool avx = (cpu_info[2] & (1 << 28)) != 0;
  if (!osxsave || !avx) {
    return false;
  }
  // 确认操作系统启用了 XMM/YMM 状态保存（XCR0 bits 1 & 2）。
  const unsigned long long xcr0 = _xgetbv(0);
  if ((xcr0 & 0x6ULL) != 0x6ULL) {
    return false;
  }
  __cpuidex(cpu_info, 7, 0);
  return (cpu_info[1] & (1 << 5)) != 0;
#elif defined(__GNUC__) || defined(__clang__)
  return __builtin_cpu_supports("avx2");
#else
  return false;
#endif
}

bool avx2_available() noexcept {
  static const bool supported = detect_avx2();
  return supported;
}
#endif

}  // namespace

void yuv420_to_rgb32(const YuvToRgbParams& params) noexcept {
#if defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_NEON)
  detail::yuv420_to_rgb32_neon(params);
#elif defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2)
  if (avx2_available()) {
    detail::yuv420_to_rgb32_avx2(params);
    return;
  }
  detail::yuv420_to_rgb32_scalar(params);
#else
  detail::yuv420_to_rgb32_scalar(params);
#endif
}

void blit_row_1to1_source_over(std::uint8_t* dst, const std::uint8_t* src, std::size_t pixel_count,
                               bool source_is_rgba, bool dst_is_black) noexcept {
#if defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_NEON)
  detail::blit_row_1to1_source_over_neon(dst, src, pixel_count, source_is_rgba, dst_is_black);
#elif defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2)
  if (avx2_available()) {
    detail::blit_row_1to1_source_over_avx2(dst, src, pixel_count, source_is_rgba, dst_is_black);
    return;
  }
  detail::blit_row_1to1_source_over_scalar(dst, src, pixel_count, source_is_rgba, dst_is_black);
#else
  detail::blit_row_1to1_source_over_scalar(dst, src, pixel_count, source_is_rgba, dst_is_black);
#endif
}

const char* active_pixel_kernel_backend() noexcept {
#if defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_NEON)
  return "neon";
#elif defined(MEDIAFLOW_PIXEL_KERNELS_ARCH_AVX2)
  return avx2_available() ? "avx2" : "scalar";
#else
  return "scalar";
#endif
}

}  // namespace mediaflow::pipeline::simd
