// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频效果阶段抽象接口与延迟契约。
//
// 约束（design: 音频渲染与延迟契约）：
// 1. 效果运行在音频图内部，样本布局固定为平面 float32（设备边界才做交错转换）。
// 2. 效果 MUST 上报自身引入的延迟；同步控制器按
//      audio_schedule(T) = T - (device_latency + effect_latency)
//    提前渲染。未上报或低报延迟导致的音画偏移判定为缺陷。
// 3. 延迟以时间表示而非样本数，避免调用方重复依赖采样率换算。
// 4. 处理路径在预渲染线程执行，不得阻塞音频回调；接口不保证并发安全。
// 5. 本头文件不包含任何平台 SDK 头文件。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

#include "mediaflow/core/error.hpp"

namespace mediaflow::hal {

// 效果链的音频格式与处理上限。
struct AudioEffectConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  std::uint32_t max_frames = 1024;  // 单次 process 的帧数上限；超限返回 invalid_argument

  friend bool operator==(const AudioEffectConfig&, const AudioEffectConfig&) noexcept = default;
};

// 音频效果接口（平台无关；平台后端若提供硬件效果也实现此接口）。
//
// 数据布局：planar float32，`planar_io` 长度为 channel_count * frames，
// 第 c 声道从 offset c * frames 开始，就地处理（输入即输出）。
//
// 生命周期：
//   1. configure(config) —— 格式变化时重新调用，内部状态清空
//   2. process() × N —— 每个处理块调用一次
//   3. reset() —— seek / epoch 变更时清空历史（不改变配置）
class IAudioEffect {
 public:
  IAudioEffect() = default;
  IAudioEffect(const IAudioEffect&) = delete;
  IAudioEffect& operator=(const IAudioEffect&) = delete;
  virtual ~IAudioEffect() = default;

  // 采样率、声道数为 0 或 max_frames 为 0 时返回 invalid_argument。
  virtual core::Status configure(const AudioEffectConfig& config) = 0;

  // 就地处理 frames 帧；未 configure 返回 not_ready，frames 超过上限返回 invalid_argument，
  // planar_io 长度不足以容纳 channel_count * frames 时返回 invalid_argument。
  virtual core::Status process(std::span<float> planar_io, std::size_t frames) = 0;

  // 效果引入的延迟；纯增益效果为 0。必须准确上报（同步模块据此提前渲染）。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;

  // 清空效果内部历史（延迟线、滤波状态等），配置保持不变。
  virtual void reset() noexcept = 0;
};

}  // namespace mediaflow::hal
