// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/video_frame.hpp"

#include <cstddef>

namespace mediaflow::pipeline {

namespace {

// 色度平面在半采样布局下的尺寸：420 水平与垂直各半，422 仅水平减半，444 全采样。
std::uint32_t chroma_shift_y(PixelLayout layout) noexcept {
  return layout == PixelLayout::yuv420p ? 1U : 0U;
}

std::size_t half_up(std::uint32_t value) noexcept {
  return (static_cast<std::size_t>(value) + 1U) / 2U;
}

}  // namespace

bool is_rgb_layout(PixelLayout layout) noexcept {
  return layout == PixelLayout::rgba8 || layout == PixelLayout::bgra8;
}

bool is_8bit_layout(const hal::ColorInfo& color) noexcept {
  return color.bit_depth == hal::BitDepth::unknown || color.bit_depth == hal::BitDepth::bit8;
}

std::size_t plane_count(PixelLayout layout) noexcept {
  if (is_rgb_layout(layout)) {
    return 1U;
  }
  return layout == PixelLayout::nv12 ? 2U : 3U;
}

std::size_t plane_width(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (plane == 0) {
    return format.width;
  }
  if (format.layout == PixelLayout::yuv444p) {
    return format.width;
  }
  // 420 / 422 / nv12 的色度水平减半；nv12 的每采样点 2 字节在 row_bytes 中体现。
  return half_up(format.width);
}

std::size_t plane_height(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (plane == 0) {
    return format.height;
  }
  if (format.layout == PixelLayout::nv12) {
    return half_up(format.height);
  }
  if (chroma_shift_y(format.layout) == 0) {
    return format.height;
  }
  return half_up(format.height);
}

std::size_t plane_row_bytes(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (plane == 0) {
    return is_rgb_layout(format.layout) ? static_cast<std::size_t>(format.width) * 4U
                                        : static_cast<std::size_t>(format.width);
  }
  if (format.layout == PixelLayout::nv12) {
    return half_up(format.width) * 2U;
  }
  return plane_width(format, plane);
}

std::size_t plane_size(const VideoFrameFormat& format, std::size_t plane) noexcept {
  return plane_row_bytes(format, plane) * plane_height(format, plane);
}

std::size_t plane_offset(const VideoFrameFormat& format, std::size_t plane) noexcept {
  std::size_t offset = 0;
  for (std::size_t index = 0; index < plane; ++index) {
    offset += plane_size(format, index);
  }
  return offset;
}

std::size_t frame_byte_size(const VideoFrameFormat& format) noexcept {
  return plane_size(format, 0) +
         (plane_count(format.layout) > 1 ? plane_size(format, 1) : 0) +
         (plane_count(format.layout) > 2 ? plane_size(format, 2) : 0);
}

}  // namespace mediaflow::pipeline
