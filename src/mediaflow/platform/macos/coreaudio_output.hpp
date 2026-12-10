// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// macOS 桌面预览用 CoreAudio / AudioQueue 音频输出后端（实现 hal::IAudioOutput）。
//
// 约束：
// - 本头不包含任何 Apple SDK 头文件（使用 PIMPL 隔离 AudioToolbox / CoreAudio 类型）；
// - 使用 AudioQueue 输出交错 float32 PCM，由系统音频管线自动适配默认输出设备的采样率与声道；
// - 音频回调仅在 AudioQueue 内部线程触发，调用方回调遵守无锁/无分配契约。

#include <chrono>
#include <memory>

#include "mediaflow/hal/audio_output.hpp"

namespace mediaflow::platform::macos {

class DesktopAudioOutput final : public hal::IAudioOutput {
 public:
  DesktopAudioOutput();
  ~DesktopAudioOutput() override;

  DesktopAudioOutput(const DesktopAudioOutput&) = delete;
  DesktopAudioOutput& operator=(const DesktopAudioOutput&) = delete;

  core::Status open(const hal::AudioOutputConfig& config) override;
  core::Status start(hal::AudioFillCallback fill, void* user) override;
  void stop() noexcept override;
  std::chrono::nanoseconds device_latency() const noexcept override;
  hal::AudioOutputConfig format() const noexcept override;
  void close() noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::macos
