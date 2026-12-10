// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 桌面预览用 WASAPI 音频输出后端（实现 hal::IAudioOutput）。
//
// 约束：
// - 本头不包含任何 Windows SDK 头文件（使用 PIMPL 隔离 WASAPI / COM 类型）；
// - 设备线程独占全部 COM / WASAPI 对象，采用 shared-mode + event-driven + AUTOCONVERTPCM，
//   自动适配系统默认声卡的采样率与声道布局；
// - 音频回调仅在设备线程触发，调用方回调遵守无锁/无分配契约。

#include <chrono>
#include <memory>

#include "mediaflow/hal/audio_output.hpp"

namespace mediaflow::platform::windows {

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

}  // namespace mediaflow::platform::windows
