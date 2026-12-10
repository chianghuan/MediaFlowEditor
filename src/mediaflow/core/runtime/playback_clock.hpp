// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 统一自适应播放主时钟（PlaybackClock）：组合 WallMediaClock 与 AudioMediaClock。
//
// 设计目标（ISSUE-04 AV Sync）：
// 1. 同一主时钟同时服务视频 PreviewSinkStage 节律呈现、后半段过期早停、驱动线程
//    追帧 skip_to / 自然结束判定与 UI 播头快照，彻底消除视频/控制面双时钟分裂；
// 2. 自动无锁接管与降级：
//    - 无音频设备/无音轨：始终运行在 Wall 模式；
//    - 已启动音频设备但首拍硬件回调尚未到达：在短暂启动宽限期（默认 80ms）内锚定起点
//      防止高延迟设备首拍微跳；若超时仍无回调（如单测 MockAudioOutput）自动切回墙钟；
//    - 收到真实硬件消费回调（frames > 0 且距上次回调 <= stall_threshold）：锁定 Audio Master
//      模式，以声卡晶振消费样本并扣除 device_latency 对齐真实出声时刻（静音期间照常锁定）；
//    - 播放中硬件回调停滞超过 stall_threshold（如拔蓝牙耳机/设备挂起）：以当前已达播头
//      无缝重锚到墙钟继续推进（C⁰ 连续、单调不倒退），防视频画面冻死。
// 3. 硬件音频回调入口 on_audio_consumed() 严格无锁、无分配，可安全运行在实时音频线程。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

#include "mediaflow/core/runtime/audio_media_clock.hpp"
#include "mediaflow/core/runtime/media_clock.hpp"

namespace mediaflow::core {

enum class PlaybackClockMode : std::uint8_t {
  wall = 0,
  audio_starting,
  audio_master,
  audio_fallback,
};

struct PlaybackClockConfig {
  std::uint32_t sample_rate = 48000;
  // 已启动音频设备后等待首拍硬件回调的宽限期；超时无回调自动转墙钟（兼容 MockAudioOutput）。
  std::chrono::milliseconds audio_startup_grace{80};
  // 音频主时钟激活后允许的最大回调停滞间隔；超时判定设备断流并无缝降级到墙钟。
  std::chrono::milliseconds audio_stall_threshold{150};
};

class PlaybackClock final : public IMediaClock {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;
  using NowFn = std::function<TimePoint()>;

  explicit PlaybackClock(PlaybackClockConfig config = {}, NowFn now = {});

  // 控制面重锚（initialize / play / pause / seek / stop / set_speed）：
  // 同步复位墙钟与音频时钟锚点，清零采样计数与降级锁存，并重置单调下界。
  void reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch, bool running,
             TimePoint at, bool audio_expected = false, std::uint32_t sample_rate = 0) noexcept;
  void reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch, bool running,
             bool audio_expected = false, std::uint32_t sample_rate = 0) noexcept;

  // 实时音频设备回调线程调用（严格无锁、无分配）：上报本拍硬件消费帧数与输出延迟。
  void on_audio_consumed(std::size_t frames, std::chrono::nanoseconds device_latency) noexcept;

  // 查询当前权威播放主时钟快照（线程安全，同代次运行期内单调不倒退）。
  MediaClockSnapshot snapshot() const noexcept override;

  // 当前所处主时钟模式（用于诊断与测试断言）。
  PlaybackClockMode mode() const noexcept;

  std::uint64_t audio_consumed_frames() const noexcept { return audio_.consumed_frames(); }

 private:
  TimePoint current_time() const noexcept;
  std::int64_t clamp_monotonic(std::int64_t candidate_ns) const noexcept;
  std::int64_t latch_or_eval_fallback(std::int64_t now_ns, std::int64_t seed_playhead_ns,
                                      double speed) const noexcept;

  NowFn now_;
  std::int64_t startup_grace_ns_ = 0;
  std::int64_t stall_threshold_ns_ = 0;

  WallMediaClock wall_;
  AudioMediaClock audio_;

  std::atomic<std::int64_t> anchor_playhead_ns_{0};
  std::atomic<std::int64_t> reset_wall_ns_{0};
  std::atomic<double> speed_{1.0};
  std::atomic<std::uint64_t> epoch_{0};
  std::atomic<bool> running_{false};
  std::atomic<bool> audio_expected_{false};

  // 由实时音频回调线程无锁更新。
  std::atomic<bool> audio_ever_ticked_{false};
  std::atomic<std::int64_t> audio_last_tick_wall_ns_{0};

  // 断流/超时降级锁存：仅在极少数降级切换点进入 fallback_mutex_，实时音频线程与正常热路径零锁。
  mutable std::mutex fallback_mutex_;
  mutable std::atomic<bool> fallback_active_{false};
  mutable std::atomic<std::int64_t> fallback_anchor_playhead_ns_{0};
  mutable std::atomic<std::int64_t> fallback_anchor_wall_ns_{0};

  // 同代次运行期单调下界（控制面 reset 时重置）。
  mutable std::atomic<std::int64_t> last_reported_ns_{0};
};

}  // namespace mediaflow::core
