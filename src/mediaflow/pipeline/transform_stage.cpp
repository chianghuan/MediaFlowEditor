// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/transform_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;

constexpr std::uint32_t kChannels = 4;

struct CropRect {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

bool config_valid(const TransformConfig& config) noexcept {
  if (!is_rgb_layout(config.frame.layout) || !is_8bit_layout(config.frame.color) ||
      config.frame.width == 0 || config.frame.height == 0) {
    return false;
  }
  if (!(config.scale_x > 0.0) || !(config.scale_y > 0.0) || !std::isfinite(config.scale_x) ||
      !std::isfinite(config.scale_y)) {
    return false;
  }
  if (config.rotation_degrees != 0 && config.rotation_degrees != 90 &&
      config.rotation_degrees != 180 && config.rotation_degrees != 270) {
    return false;
  }
  if (config.crop_x >= config.frame.width || config.crop_y >= config.frame.height) {
    return false;
  }
  return true;
}

CropRect crop_rect(const TransformConfig& config) noexcept {
  CropRect rect;
  rect.x = config.crop_x;
  rect.y = config.crop_y;
  rect.width = config.crop_width == 0 ? config.frame.width - config.crop_x : config.crop_width;
  rect.height = config.crop_height == 0 ? config.frame.height - config.crop_y : config.crop_height;
  if (rect.width > config.frame.width - config.crop_x ||
      rect.height > config.frame.height - config.crop_y) {
    return CropRect{};
  }
  return rect;
}

std::uint32_t scaled_extent(std::uint32_t extent, double scale) noexcept {
  const auto value = static_cast<long long>(std::llround(static_cast<double>(extent) * scale));
  return static_cast<std::uint32_t>(std::max<long long>(1, value));
}

bool rotated(const TransformConfig& config) noexcept {
  return config.rotation_degrees == 90 || config.rotation_degrees == 270;
}

VideoFrameFormat output_format_of(const TransformConfig& config) {
  VideoFrameFormat output = config.frame;
  output.width = config.output_width();
  output.height = config.output_height();
  return output;
}

}  // namespace

std::uint32_t TransformConfig::output_width() const noexcept {
  if (!config_valid(*this)) {
    return 0;
  }
  const CropRect rect = crop_rect(*this);
  if (rect.width == 0 || rect.height == 0) {
    return 0;
  }
  const std::uint32_t scaled = scaled_extent(rect.width, scale_x);
  const std::uint32_t scaled_height = scaled_extent(rect.height, scale_y);
  return rotated(*this) ? scaled_height : scaled;
}

std::uint32_t TransformConfig::output_height() const noexcept {
  if (!config_valid(*this)) {
    return 0;
  }
  const CropRect rect = crop_rect(*this);
  if (rect.width == 0 || rect.height == 0) {
    return 0;
  }
  const std::uint32_t scaled = scaled_extent(rect.width, scale_x);
  const std::uint32_t scaled_height = scaled_extent(rect.height, scale_y);
  return rotated(*this) ? scaled : scaled_height;
}

TransformStage::TransformStage(std::string_view name, core::Executor& executor,
                               TransformConfig config)
    : core::VideoStage(name, executor),
      config_(config),
      output_pool_(core::byte_buffer_traits(frame_byte_size(output_format_of(config)))) {}

core::Task<VideoResult> TransformStage::on_execute(const core::VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult upstream = co_await execute_input(0, token);
  if (upstream.status != core::StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  const CropRect rect = crop_rect(config_);
  const std::uint32_t width = config_.output_width();
  const std::uint32_t height = config_.output_height();
  if (!config_valid(config_) || rect.width == 0 || rect.height == 0 || width == 0 ||
      height == 0 || upstream.frame.payload() == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  if (upstream.frame.size() < frame_byte_size(config_.frame)) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  core::BufferHandle handle = output_pool_.acquire();
  if (!handle.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const auto* source = static_cast<const std::uint8_t*>(upstream.frame.payload());
  auto* destination = static_cast<std::uint8_t*>(handle.data());
  if (destination == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  // 翻转/旋转作用在缩放后的中间图（w0 x h0）上。
  const std::uint32_t mid_width = scaled_extent(rect.width, config_.scale_x);
  const std::uint32_t mid_height = scaled_extent(rect.height, config_.scale_y);

  // 无裁剪、无缩放的纯旋转/翻转快速路径：16x16 分块 32-bit 搬运，避免 90°/270° 跨行写引发 L1 Cache 抖动。
  if (config_.scale_x == 1.0 && config_.scale_y == 1.0 && rect.x == 0 && rect.y == 0 &&
      rect.width == config_.frame.width && rect.height == config_.frame.height) {
    const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(source);
    auto* dst_u32 = reinterpret_cast<std::uint32_t*>(destination);
    const std::uint32_t src_w = config_.frame.width;
    const std::uint32_t src_h = config_.frame.height;
    constexpr std::uint32_t kTile = 16U;

    for (std::uint32_t by = 0; by < height; by += kTile) {
      const std::uint32_t y_end = std::min(by + kTile, height);
      for (std::uint32_t bx = 0; bx < width; bx += kTile) {
        const std::uint32_t x_end = std::min(bx + kTile, width);
        for (std::uint32_t dy = by; dy < y_end; ++dy) {
          std::uint32_t* dst_row = dst_u32 + static_cast<std::size_t>(dy) * width;
          for (std::uint32_t dx = bx; dx < x_end; ++dx) {
            std::uint32_t mx = dx;
            std::uint32_t my = dy;
            switch (config_.rotation_degrees) {
              case 90:
                mx = dy;
                my = src_h - 1U - dx;
                break;
              case 180:
                mx = src_w - 1U - dx;
                my = src_h - 1U - dy;
                break;
              case 270:
                mx = src_w - 1U - dy;
                my = dx;
                break;
              case 0:
              default:
                break;
            }
            if (config_.flip_horizontal) {
              mx = src_w - 1U - mx;
            }
            if (config_.flip_vertical) {
              my = src_h - 1U - my;
            }
            dst_row[dx] = src_u32[static_cast<std::size_t>(my) * src_w + mx];
          }
        }
      }
    }
    co_return VideoResult::success(core::FrameRef(std::move(handle)));
  }

  const std::size_t source_stride = static_cast<std::size_t>(config_.frame.width) * kChannels;

  for (std::uint32_t dy = 0; dy < height; ++dy) {
    for (std::uint32_t dx = 0; dx < width; ++dx) {
      // 1) 旋转逆映射：目标坐标 → 翻转前的中间图坐标。
      std::uint32_t mx = 0;
      std::uint32_t my = 0;
      switch (config_.rotation_degrees) {
        case 90:
          mx = dy;
          my = mid_height - 1U - dx;
          break;
        case 180:
          mx = mid_width - 1U - dx;
          my = mid_height - 1U - dy;
          break;
        case 270:
          mx = mid_width - 1U - dy;
          my = dx;
          break;
        case 0:
        default:
          mx = dx;
          my = dy;
          break;
      }
      // 2) 翻转逆映射。
      if (config_.flip_horizontal) {
        mx = mid_width - 1U - mx;
      }
      if (config_.flip_vertical) {
        my = mid_height - 1U - my;
      }
      // 3) 缩放逆映射（最近邻），再回到源图裁剪区域。
      const auto sx_offset =
          static_cast<std::uint32_t>(static_cast<double>(mx) / config_.scale_x);
      const auto sy_offset =
          static_cast<std::uint32_t>(static_cast<double>(my) / config_.scale_y);
      const std::uint32_t sx = rect.x + std::min(sx_offset, rect.width - 1U);
      const std::uint32_t sy = rect.y + std::min(sy_offset, rect.height - 1U);

      const std::size_t source_index =
          static_cast<std::size_t>(sy) * source_stride + static_cast<std::size_t>(sx) * kChannels;
      const std::size_t destination_index =
          (static_cast<std::size_t>(dy) * width + dx) * kChannels;
      for (std::uint32_t channel = 0; channel < kChannels; ++channel) {
        destination[destination_index + channel] = source[source_index + channel];
      }
    }
  }

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
