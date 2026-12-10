// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/mock/mock_audio_effect.hpp"

#include <algorithm>

namespace mediaflow::hal {

core::Status MockAudioEffect::configure(const AudioEffectConfig& config) {
  if (config.sample_rate == 0 || config.channel_count == 0 || config.max_frames == 0) {
    return core::ErrorCode::invalid_argument;
  }
  config_ = config;
  delay_line_.assign(static_cast<std::size_t>(config.channel_count) * delay_frames_, 0.0F);
  write_pos_ = 0;
  configured_ = true;
  return {};
}

core::Status MockAudioEffect::process(std::span<float> planar_io, std::size_t frames) {
  if (!configured_) return core::ErrorCode::not_ready;
  if (frames > config_.max_frames) return core::ErrorCode::invalid_argument;
  if (planar_io.size() < static_cast<std::size_t>(config_.channel_count) * frames) {
    return core::ErrorCode::invalid_argument;
  }
  if (delay_frames_ == 0) return {};  // 直通

  const std::size_t frame_stride = frames;
  auto* base = planar_io.data();
  for (std::size_t n = 0; n < frames; ++n) {
    for (std::uint32_t ch = 0; ch < config_.channel_count; ++ch) {
      float& sample = base[static_cast<std::size_t>(ch) * frame_stride + n];
      const float input = sample;
      float& delayed = delay_line_[static_cast<std::size_t>(ch) * delay_frames_ + write_pos_];
      sample = delayed;
      delayed = input;
    }
    if (++write_pos_ == delay_frames_) write_pos_ = 0;
  }
  return {};
}

std::chrono::nanoseconds MockAudioEffect::latency() const noexcept {
  if (!configured_ || delay_frames_ == 0 || config_.sample_rate == 0) {
    return std::chrono::nanoseconds{0};
  }
  const double seconds = static_cast<double>(delay_frames_) / static_cast<double>(config_.sample_rate);
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds));
}

void MockAudioEffect::reset() noexcept {
  std::fill(delay_line_.begin(), delay_line_.end(), 0.0F);
  write_pos_ = 0;
}

}  // namespace mediaflow::hal
