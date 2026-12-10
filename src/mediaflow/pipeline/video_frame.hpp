// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 紧凑像素帧布局（video-compose-export D-A）。
//
// 色彩转换、几何变换、转场与基础效果以「按平面紧排的字节」为载荷：
//   - 它是确定性参考实现，可用已知色卡与参考帧做容差验证；
//   - 不引入任何平台像素缓冲类型，便于在无 GPU 的导出/测试路径复用。
//
// 只描述 8bit 布局；10/12bit 与浮点表面由平台后端在 HAL 内处理，本层显式拒绝。

#include <cstddef>
#include <cstdint>

#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::pipeline {

enum class PixelLayout : std::uint8_t {
  rgba8 = 0,  // 1 平面，4 字节/像素（R, G, B, A）
  bgra8,      // 1 平面，4 字节/像素（B, G, R, A）
  yuv420p,    // Y + U + V，色度水平/垂直各半
  yuv422p,    // Y + U + V，色度仅水平减半
  yuv444p,    // Y + U + V，全采样
  nv12,       // Y + 交错 UV
};

struct VideoFrameFormat {
  PixelLayout layout = PixelLayout::rgba8;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  hal::ColorInfo color;

  bool operator==(const VideoFrameFormat&) const noexcept = default;
};

bool is_rgb_layout(PixelLayout layout) noexcept;

// 8bit 或未声明位深视为可处理；10/12/float16 由调用方显式失败。
bool is_8bit_layout(const hal::ColorInfo& color) noexcept;

std::size_t plane_count(PixelLayout layout) noexcept;
std::size_t plane_width(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t plane_height(const VideoFrameFormat& format, std::size_t plane) noexcept;
// 单行像素字节数（含交错分量，如 nv12 的 UV）。
std::size_t plane_row_bytes(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t plane_size(const VideoFrameFormat& format, std::size_t plane) noexcept;
// 平面在紧凑载荷内的起始偏移（前面的平面之和）。
std::size_t plane_offset(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t frame_byte_size(const VideoFrameFormat& format) noexcept;

}  // namespace mediaflow::pipeline
