// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 基于音频硬件输出采样数的播放主时钟（AudioMediaClock）。
//
// 原理：
// - 音频设备回调每消费 N 帧有效混音样本，调用 on_frames_consumed(N, device_latency)
//   更新原子采样计数与最新回调时间戳（无锁、无分配，可安全在设备回调线程执行）；
// - 视频侧（PreviewSinkStage / 过期早停）通过统一 IMediaClock::snapshot() 查询：
//     playhead = anchor_playhead + ((played_samples / sample_rate) + clamped_wall_interp) * speed
//                - device_latency
//   天然对齐到声音真实从耳机/扬声器出来的时刻（自动补偿蓝牙耳机等硬件延迟）。
// - 未启动或无音频输出时可切回 WallMediaClock，或把 anchor 暂停冻结。

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>

#include "mediaflow/core/runtime/media_clock.hpp"

namespace mediaflow::core {

class AudioMediaClock final : public IMediaClock {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;
  using NowFn = std::function<TimePoint()>;

  explicit AudioMediaClock(std::uint32_t sample_rate = 48000, NowFn now = {});

  // 控制面重锚（play / pause / seek / stop / set_speed）：
  // 会把已消费采样计数清零，从新的 anchor_playhead 开始累计。
  void reset_anchor(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                    bool running, std::uint32_t sample_rate = 0) noexcept;

  // 音频设备回调线程调用（严格无锁）：上报本次实际播放的有效帧数及当前硬件输出延迟。
  void on_frames_consumed(std::size_t frames, std::chrono::nanoseconds device_latency) noexcept;

  MediaClockSnapshot snapshot() const noexcept override;

  std::uint64_t consumed_frames() const noexcept {
    return consumed_frames_.load(std::memory_order_acquire);
  }

 private:
  TimePoint current_time() const noexcept;

  NowFn now_;
  // 全部使用原子变量：设备回调线程与视频读取线程彻底无锁并发安全。
  std::atomic<std::int64_t> anchor_playhead_ns_{0};
  std::atomic<double> speed_{1.0};
  std::atomic<std::uint64_t> epoch_{0};
  std::atomic<bool> running_{false};
  std::atomic<std::uint32_t> sample_rate_{48000};

  std::atomic<std::uint64_t> consumed_frames_{0};
  std::atomic<std::int64_t> device_latency_ns_{0};
  std::atomic<std::int64_t> last_callback_wall_ns_{0};
};

}  // namespace mediaflow::core
