// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 音频设备：不产生真实声音，按「设备时钟」被测试显式拉取。
//
// 用途：验证 IAudioOutput 的拉模型契约——
//   - fill 必须在一次调用内填满整段输出；
//   - 欠载时由调用方（回调实现）填静音，设备不做补偿；
//   - stop 之后不再拉取。
//
// 该头只属于 mediaflow_hal_mock，不属于平台无关接口面。

#include <chrono>
#include <cstddef>
#include <span>

#include "mediaflow/hal/audio_output.hpp"

namespace mediaflow::hal {

class MockAudioOutput final : public IAudioOutput {
 public:
  explicit MockAudioOutput(std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(5));

  // ─── IAudioOutput ───
  core::Status open(const AudioOutputConfig& config) override;
  core::Status start(AudioFillCallback fill, void* user) override;
  void stop() noexcept override;
  std::chrono::nanoseconds device_latency() const noexcept override;
  AudioOutputConfig format() const noexcept override;
  void close() noexcept override;

  // ─── mock 诊断 / 测试驱动 ───

  // 模拟设备请求一个 quantum：先用 NaN 填充 out，再调用 fill。
  // 返回仍为 NaN 的样本数：0 表示回调填满了整段；非 0 表示回调未履行契约。
  // 未 start 时不调用 fill，返回 out.size()。
  std::size_t pull(std::span<float> out);

  std::size_t pull_count() const noexcept { return pull_count_; }
  bool running() const noexcept { return running_; }

 private:
  std::chrono::nanoseconds fixed_latency_;
  AudioOutputConfig config_;
  AudioFillCallback fill_ = nullptr;
  void* user_ = nullptr;
  bool opened_ = false;
  bool running_ = false;
  std::size_t pull_count_ = 0;
};

}  // namespace mediaflow::hal
