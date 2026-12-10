// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/transition_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;
using core::StageStatus;

bool config_supported(const TransitionConfig& config) noexcept {
  return is_rgb_layout(config.frame.layout) && is_8bit_layout(config.frame.color) &&
         config.frame.width > 0 && config.frame.height > 0 &&
         config.mode == TransitionMode::cross_dissolve;
}

std::uint8_t mix_channel(std::uint8_t from, std::uint8_t to, double progress) noexcept {
  const double value = static_cast<double>(from) +
                       (static_cast<double>(to) - static_cast<double>(from)) * progress;
  return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 255.0)));
}

}  // namespace

double TransitionConfig::progress(std::chrono::nanoseconds timestamp) const noexcept {
  if (duration <= std::chrono::nanoseconds::zero()) {
    return timestamp < start ? 0.0 : 1.0;
  }
  if (timestamp <= start) {
    return 0.0;
  }
  const auto elapsed = timestamp - start;
  if (elapsed >= duration) {
    return 1.0;
  }
  return static_cast<double>(elapsed.count()) / static_cast<double>(duration.count());
}

TransitionStage::TransitionStage(std::string_view name, core::Executor& executor,
                                 TransitionConfig config)
    : core::VideoStage(name, executor),
      config_(config),
      output_pool_(core::byte_buffer_traits(frame_byte_size(config.frame))) {}

core::Task<VideoResult> TransitionStage::on_execute(const core::VideoToken& token) {
  if (inputs().size() != 2) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult a = co_await execute_input(0, token);
  if (a.status != StageStatus::ok) {
    co_return a;
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  VideoResult b = co_await execute_input(1, token);
  if (b.status != StageStatus::ok) {
    co_return b;
  }
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (!a.frame.valid() || !b.frame.valid()) {
    co_return VideoResult::missing();
  }
  if (!config_supported(config_) || a.frame.payload() == nullptr || b.frame.payload() == nullptr ||
      a.frame.size() < frame_byte_size(config_.frame) ||
      b.frame.size() < frame_byte_size(config_.frame)) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const double progress = config_.progress(token.timeline_ts);
  if (progress <= 0.0) {
    co_return VideoResult::success(std::move(a.frame));
  }
  if (progress >= 1.0) {
    co_return VideoResult::success(std::move(b.frame));
  }

  core::BufferHandle handle = output_pool_.acquire();
  if (!handle.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const auto* from = static_cast<const std::uint8_t*>(a.frame.payload());
  const auto* to = static_cast<const std::uint8_t*>(b.frame.payload());
  auto* destination = static_cast<std::uint8_t*>(handle.data());
  if (destination == nullptr) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  const std::size_t byte_count = frame_byte_size(config_.frame);
  for (std::size_t index = 0; index < byte_count; ++index) {
    destination[index] = mix_channel(from[index], to[index], progress);
  }

  co_return VideoResult::success(core::FrameRef(std::move(handle)));
}

}  // namespace mediaflow::pipeline
