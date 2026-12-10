// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 音频效果：一个纯延迟线。
//
// 用途：验证延迟契约——效果必须上报自身引入的延迟，且预卷/尾部裁剪可据此
// 让输出与时间线严格对齐。mock 不做任何美化处理，只按配置的帧数延迟。
//
// 该头只属于 mediaflow_hal_mock，不属于平台无关接口面。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/audio_effect.hpp"

namespace mediaflow::hal {

class MockAudioEffect final : public IAudioEffect {
 public:
  // delay_frames == 0 时为直通效果（latency 为 0）。
  explicit MockAudioEffect(std::uint32_t delay_frames = 0) : delay_frames_(delay_frames) {}

  // ─── IAudioEffect ───
  core::Status configure(const AudioEffectConfig& config) override;
  core::Status process(std::span<float> planar_io, std::size_t frames) override;
  std::chrono::nanoseconds latency() const noexcept override;
  void reset() noexcept override;

  // ─── mock 诊断 ───
  std::uint32_t delay_frames() const noexcept { return delay_frames_; }

 private:
  std::uint32_t delay_frames_;
  bool configured_ = false;
  AudioEffectConfig config_;
  std::vector<float> delay_line_;  // channel_count * delay_frames_
  std::size_t write_pos_ = 0;
};

}  // namespace mediaflow::hal
