// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 播放主时钟抽象（IMediaClock）与墙钟实现（WallMediaClock）。
//
// 设计定位：
// - 为生产端追帧、流水线后半段过期早停、PreviewSinkStage 节律呈现提供统一只读时间基准。
// - 当前纯视频阶段由 WallMediaClock（基于单调墙钟锚点反演）驱动；
// - 未来接入 AudioFlow 时，可在同一接口下替换为基于音频输出硬件采样数的 AudioMasterClock，
//   视频侧流水线与呈现逻辑无需修改。

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>

namespace mediaflow::core {

struct MediaClockSnapshot {
  std::chrono::nanoseconds playhead{0};
  double speed = 1.0;
  std::uint64_t epoch = 0;
  bool running = false;
};

class IMediaClock {
 public:
  IMediaClock() = default;
  IMediaClock(const IMediaClock&) = delete;
  IMediaClock& operator=(const IMediaClock&) = delete;
  virtual ~IMediaClock() = default;

  // 返回当前权威播放时钟快照；必须线程安全，允许在任意执行器/strand 上调用。
  virtual MediaClockSnapshot snapshot() const noexcept = 0;
};

// 基于单调墙钟锚点反演的默认主时钟实现。
// 支持注入 NowFn，便于单元测试确定性推进时间。
class WallMediaClock final : public IMediaClock {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;
  using NowFn = std::function<TimePoint()>;

  explicit WallMediaClock(NowFn now = {});

  // 原子更新时钟锚点（由控制面在 play / pause / seek / stop / set_speed 后调用）。
  void update(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch, bool running,
              TimePoint at) noexcept;
  void update(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
              bool running) noexcept;

  MediaClockSnapshot snapshot() const noexcept override;

 private:
  TimePoint current_time() const noexcept;

  NowFn now_;
  mutable std::mutex mutex_;
  std::chrono::nanoseconds anchor_playhead_{0};
  TimePoint anchor_wall_{};
  double speed_ = 1.0;
  std::uint64_t epoch_ = 0;
  bool running_ = false;
};

}  // namespace mediaflow::core
