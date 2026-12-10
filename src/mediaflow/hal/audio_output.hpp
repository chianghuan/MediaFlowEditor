// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频渲染（播放设备输出）抽象接口。
//
// 约束（全部来自 design）：
// 1. 音频渲染是同步拉模型：设备按自身时钟请求样本区间，回调必须在该次调用内填满整段输出。
// 2. 设备边界固定为交错 float32——AAudio 原生交错，iOS 可申请交错格式；引擎内部统一
//    平面 float32，边界转换由预渲染线程完成，不在回调内做。
// 3. 回调在设备线程上执行，禁止挂起、加锁、堆分配、等待其他执行器；欠载由调用方
//    在回调内填静音，设备不做补偿。
// 4. 首版音频解码与编码不进入 HAL：它们只走 FFmpeg，实现位于 ffmpeg/ 子树。
//    本层不定义 IAudioDecoder / IAudioEncoder。
// 5. 本头文件不包含任何平台 SDK 头文件；平台差异经能力查询暴露。

#include <chrono>
#include <cstdint>
#include <span>

#include "mediaflow/core/error.hpp"

namespace mediaflow::hal {

// 设备输出配置。设备边界不支持逐后端协商采样格式：一律为交错 float32。
struct AudioOutputConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;

  friend bool operator==(const AudioOutputConfig&, const AudioOutputConfig&) noexcept = default;
};

// 设备拉取回调：把 interleaved_out 整段填满。
// out 的样本数一定是 channel_count 的整数倍；回调不得挂起/加锁/分配。
using AudioFillCallback = void (*)(void* user, std::span<float> interleaved_out);

// 音频设备输出接口（平台后端必须实现）。
//
// 生命周期：
//   1. open(config) —— 校验并打开设备
//   2. start(fill, user) —— 设备开始按自身时钟反复调用 fill
//   3. stop() —— 停止拉取；可再次 start
//   4. close() —— 释放设备；可再次 open
//
// 线程模型：open/start/stop/close 由控制线程调用；fill 在设备线程执行。
// 接口不保证这些调用之间的并发安全，由调用方串行化控制面调用。
class IAudioOutput {
 public:
  IAudioOutput() = default;
  IAudioOutput(const IAudioOutput&) = delete;
  IAudioOutput& operator=(const IAudioOutput&) = delete;
  virtual ~IAudioOutput() = default;

  // 采样率或声道数为 0 时返回 invalid_argument；设备不可用时返回 audio_failed。
  virtual core::Status open(const AudioOutputConfig& config) = 0;

  // 未 open 时返回 not_ready；fill 为空或已在运行时返回 invalid_argument。
  virtual core::Status start(AudioFillCallback fill, void* user) = 0;

  // 幂等：未运行时调用无副作用。
  virtual void stop() noexcept = 0;

  // 设备延迟估计（设备缓冲 + 驱动延迟），同步模块在播放期周期性读取。
  virtual std::chrono::nanoseconds device_latency() const noexcept = 0;

  // 已打开配置；未 open 时返回默认构造值。
  virtual AudioOutputConfig format() const noexcept = 0;

  // 幂等：重复 close 无副作用。
  virtual void close() noexcept = 0;
};

}  // namespace mediaflow::hal
