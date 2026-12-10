// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/mock/mock_audio_output.hpp"

#include <algorithm>
#include <limits>

namespace mediaflow::hal {

MockAudioOutput::MockAudioOutput(std::chrono::nanoseconds fixed_latency)
    : fixed_latency_(fixed_latency) {}

core::Status MockAudioOutput::open(const AudioOutputConfig& config) {
  if (config.sample_rate == 0 || config.channel_count == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (opened_) {
    return core::ErrorCode::invalid_argument;  // 已在打开状态，调用方应先 close
  }
  config_ = config;
  opened_ = true;
  return {};
}

core::Status MockAudioOutput::start(AudioFillCallback fill, void* user) {
  if (!opened_) return core::ErrorCode::not_ready;
  if (fill == nullptr || running_) return core::ErrorCode::invalid_argument;
  fill_ = fill;
  user_ = user;
  running_ = true;
  return {};
}

void MockAudioOutput::stop() noexcept {
  running_ = false;
  fill_ = nullptr;
  user_ = nullptr;
}

std::chrono::nanoseconds MockAudioOutput::device_latency() const noexcept {
  return fixed_latency_;
}

AudioOutputConfig MockAudioOutput::format() const noexcept { return config_; }

void MockAudioOutput::close() noexcept {
  stop();
  opened_ = false;
}

std::size_t MockAudioOutput::pull(std::span<float> out) {
  constexpr float kUnfilled = std::numeric_limits<float>::quiet_NaN();
  std::fill(out.begin(), out.end(), kUnfilled);

  if (!running_ || fill_ == nullptr) return out.size();

  ++pull_count_;
  fill_(user_, out);

  return static_cast<std::size_t>(std::count_if(out.begin(), out.end(),
                                                [](float sample) { return sample != sample; }));
}

}  // namespace mediaflow::hal
