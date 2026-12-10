// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/video_effect_stage.hpp"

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
constexpr std::uint32_t kMaxLutSize = 256;

bool params_supported(const VideoEffectParams& params) noexcept {
  if (!std::isfinite(params.opacity) || params.opacity < 0.0 || params.opacity > 1.0) {
    return false;
  }
  return !params.lut || params.lut->valid();
}

bool config_supported(const VideoEffectConfig& config) noexcept {
  return is_rgb_layout(config.frame.layout) && is_8bit_layout(config.frame.color) &&
         config.frame.width > 0 && config.frame.height > 0;
}

// 最近邻查表索引：value 0..255 → 0..size-1（四舍五入）。
std::uint32_t lut_index(std::uint8_t value, std::uint32_t size) noexcept {
  const std::uint32_t span = size - 1U;
  return (static_cast<std::uint32_t>(value) * span + 127U) / 255U;
}

std::uint8_t scale_alpha(std::uint8_t alpha, double opacity) noexcept {
  const double value = static_cast<double>(alpha) * opacity;
  return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 255.0)));
}

}  // namespace

bool Lut3D::valid() const noexcept {
  if (size < 2 || size > kMaxLutSize) {
    return false;
  }
  const auto expected = static_cast<std::uint64_t>(size) * size * size * 3U;
  return rgb.size() == expected;
}

VideoEffectStage::VideoEffectStage(std::string_view name, core::Executor& executor,
                                   VideoEffectConfig config)
    : core::VideoStage(name, executor),
      config_(config),
      output_pool_(core::byte_buffer_traits(frame_byte_size(config.frame))) {}

void VideoEffectStage::set_params(VideoEffectParams params) { params_ = std::move(params); }

core::Task<VideoResult> VideoEffectStage::on_execute(const core::VideoToken& token) {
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
  if (!config_supported(config_) || !params_supported(params_) ||
      upstream.frame.payload() == nullptr ||
      upstream.frame.size() < frame_byte_size(config_.frame)) {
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

  const Lut3D* lut = params_.lut.get();
  const std::size_t pixel_count =
      static_cast<std::size_t>(config_.frame.width) * config_.frame.height;

  for (std::size_t pixel = 0; pixel < pixel_count; ++pixel) {
    const std::size_t index = pixel * kChannels;
    if (lut != nullptr) {
      const std::uint32_t r = lut_index(source[index + 0], lut->size);
      const std::uint32_t g = lut_index(source[index + 1], lut->size);
      const std::uint32_t b = lut_index(source[index + 2], lut->size);
      const std::size_t entry =
          (static_cast<std::size_t>(r) +
           static_cast<std::size_t>(g) * lut->size +
           static_cast<std::size_t>(b) * lut->size * lut->size) *
          3U;
      destination[index + 0] = lut->rgb[entry + 0];
      destination[index + 1] = lut->rgb[entry + 1];
      destination[index + 2] = lut->rgb[entry + 2];
    } else {
      destination[index + 0] = source[index + 0];
      destination[index + 1] = source[index + 1];
      destination[index + 2] = source[index + 2];
    }
    destination[index + 3] = scale_alpha(source[index + 3], params_.opacity);
  }

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
