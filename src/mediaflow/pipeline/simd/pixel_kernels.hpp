// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 平台无关的 CPU 像素内核接口：将 ARM64 NEON、x86_64 AVX2（含 Windows MSVC）
// 与标量兜底实现隔离在独立编译单元之后，供 ColorConvertStage 与 DesktopCpuRenderer 调用。
//
// 约束：本头不包含任何平台或架构 intrinsic 头文件，上层业务零 #ifdef。

#include <cstddef>
#include <cstdint>

#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::pipeline::simd {

// Q13 定点整数色彩矩阵：系数全部落在 int16 范围内，兼容 ARM64 NEON 与 x86_64 AVX2，
// 与精确 double 路径误差 ≤ 1 LSB。
//   Yd = Y - y_offset, Ud = U - 128, Vd = V - 128
//   R = (Yd * y_scale + Vd * r_v + 4096) >> 13
//   G = (Yd * y_scale + Ud * g_u + Vd * g_v + 4096) >> 13
//   B = (Yd * y_scale + Ud * b_u + 4096) >> 13
struct IntMatrixQ13 {
  std::uint8_t y_offset = 16;
  std::int16_t y_scale = 9539;
  std::int16_t r_v = 14686;
  std::int16_t g_u = -1747;
  std::int16_t g_v = -4365;
  std::int16_t b_u = 17305;
};

struct YuvToRgbParams {
  const std::uint8_t* y_plane = nullptr;
  std::size_t y_stride = 0;
  const std::uint8_t* u_plane = nullptr;  // NV12 时指向交错 UV 平面
  std::size_t u_stride = 0;
  const std::uint8_t* v_plane = nullptr;  // NV12 时可为 nullptr
  std::size_t v_stride = 0;
  std::uint8_t* dst = nullptr;
  std::size_t dst_stride = 0;
  std::size_t width = 0;
  std::size_t height = 0;
  IntMatrixQ13 matrix{};
  bool nv12 = false;
  bool dst_bgra = false;
};

// YUV420P / NV12 → RGBA8 / BGRA8 色彩转换（按运行期 CPU 能力自动分派 NEON / AVX2 / Scalar）。
void yuv420_to_rgb32(const YuvToRgbParams& params) noexcept;

// 单像素 BGRA 整数定点混合（支持 source_over / add / multiply 与不透明短路）。
void blend_pixel_bgra(std::uint8_t* dst, const std::uint8_t* src, bool source_is_rgba,
                      std::uint32_t opacity_u8, hal::BlendMode mode, bool dst_is_black) noexcept;

// 1:1 缩放、opacity=1、source_over 整行快速合成：全不透明像素走 SIMD 直拷/通道交换，
// 含半透明像素自动回落精确混合。
void blit_row_1to1_source_over(std::uint8_t* dst, const std::uint8_t* src, std::size_t pixel_count,
                               bool source_is_rgba, bool dst_is_black) noexcept;

// 返回当前运行期激活的像素内核后端名（"neon" / "avx2" / "scalar"），用于诊断与测试。
const char* active_pixel_kernel_backend() noexcept;

}  // namespace mediaflow::pipeline::simd
