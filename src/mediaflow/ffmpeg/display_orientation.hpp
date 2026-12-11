// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 容器 DisplayMatrix / 老式 rotate 元数据 / SAR 几何解析工具（内部公共模块）。
//
// 规范约定（ISO/IEC 14496-12 / QuickTime / FFmpeg）：
//  1. 展示几何严格按「有效像素 → SAR 还原方形像素 → 水平翻转 → 顺时针旋转」顺序计算；
//  2. 任意 3x3 正交 DisplayMatrix 均无损拆解为 (flip_horizontal, rotation_cw)，
//     与 TransformStage 的固定顺序（先 Flip 再 Rotate）完全一致；
//  3. 本头不暴露任何 libav 头文件（仅前向声明 AVFormatContext / AVStream / AVFrame）。

#include <cstdint>
#include <utility>

struct AVFormatContext;
struct AVFrame;
struct AVStream;

namespace mediaflow::ffmpeg {

struct DisplayOrientation {
  int rotation_cw = 0;          // 顺时针旋转角：0 / 90 / 180 / 270
  bool flip_horizontal = false; // 旋转前是否水平镜像翻转

  bool is_identity() const noexcept { return rotation_cw == 0 && !flip_horizontal; }
  bool swaps_dimensions() const noexcept { return rotation_cw == 90 || rotation_cw == 270; }
  bool operator==(const DisplayOrientation&) const noexcept = default;
};

struct DisplayGeometry {
  std::uint32_t display_width = 0;
  std::uint32_t display_height = 0;
  std::uint32_t sar_num = 1;
  std::uint32_t sar_den = 1;
  double sar_scale_x = 1.0;
  double sar_scale_y = 1.0;
  DisplayOrientation orientation;

  bool needs_transform() const noexcept {
    return !orientation.is_identity() || sar_num != sar_den;
  }
};

// 将任意顺时针角度归约到最近的 90° 倍数（0 / 90 / 180 / 270）。
int normalize_rotation_cw(double degrees) noexcept;

// 解析 ISO/IEC 14496-12 / FFmpeg 9 元素 DisplayMatrix（行向量右乘，16.16 定点）。
// 自动处理 det < 0 的镜像翻转矩阵，输出与「先水平翻转、再顺时针旋转」等价的参数。
DisplayOrientation parse_display_matrix(const std::int32_t matrix[9]) noexcept;

// 从 AVStream 解析方向：优先 AV_PKT_DATA_DISPLAYMATRIX，兜底老式 stream->metadata["rotate"]。
DisplayOrientation resolve_stream_orientation(const AVStream* stream) noexcept;

// 从 AVFrame + AVStream 解析方向：
// 优先级 AV_FRAME_DATA_DISPLAYMATRIX → AV_PKT_DATA_DISPLAYMATRIX → stream->metadata["rotate"]。
DisplayOrientation resolve_frame_orientation(const AVFrame* frame,
                                             const AVStream* stream) noexcept;

// 提取流的有效 SAR（无效或 0/1 时归约为 {1, 1}）。
std::pair<std::uint32_t, std::uint32_t> resolve_stream_sar(AVFormatContext* format_ctx,
                                                           AVStream* stream) noexcept;

// 按「SAR 还原方形像素（朝不缩小方向取整）→ 90°/270° 宽高互换」计算最终展示尺寸与缩放因子。
DisplayGeometry compute_display_geometry(std::uint32_t coded_width, std::uint32_t coded_height,
                                         std::uint32_t sar_num, std::uint32_t sar_den,
                                         DisplayOrientation orientation) noexcept;

}  // namespace mediaflow::ffmpeg
