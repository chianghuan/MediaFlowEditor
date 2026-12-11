// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 播放传输状态（playback-sync D6/D10）。所有可变状态归属 control strand；
// epoch 由 EpochSource 统一发布，seek、变速与停止共用硬取消路径。

#include <chrono>
#include <cstdint>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"

namespace mediaflow::core {

class SerialExecutor;
class TokenAdmission;

enum class TransportState : std::uint8_t {
  stopped,
  playing,
  paused,
};

struct TransportSnapshot {
  std::chrono::nanoseconds playhead{0};
  double speed = 1.0;
  std::uint64_t epoch = 0;
  TransportState state = TransportState::stopped;
};

class Transport {
 public:
  // 单调墙钟：driver 每拍提供读数，位置由锚点求值（D7）。
  using TimePoint = std::chrono::steady_clock::time_point;
  static TimePoint now() noexcept { return std::chrono::steady_clock::now(); }

  explicit Transport(SerialExecutor& executor) noexcept;

  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;

  // play/pause 只改变运行状态，不推进 epoch；pause 已发放的 token 允许完成。
  // 播放态位置 = 锚点位置 + (at - 锚点时刻) × 速率；pause 在 at 处冻结。
  Task<TransportSnapshot> play(TimePoint at = now());
  Task<TransportSnapshot> pause(TimePoint at = now());
  // 按外部权威主时钟（如 Audio Master）的播头直接冻结，不推进 epoch。
  Task<TransportSnapshot> pause_at(std::chrono::nanoseconds playhead);

  // stop 保留播放头，但使旧代次在途工作失效；重复 stop 是空操作。
  Task<TransportSnapshot> stop(TokenAdmission& admission, TimePoint at = now());

  // seek 保持原运行状态；即使落点不变也刷新代次，避免复用旧定位状态。
  Task<Expected<TransportSnapshot>> seek(std::chrono::nanoseconds position,
                                         TokenAdmission& admission, TimePoint at = now());

  // scrub 软推进：更新播放头并调用 EpochSource::advance()（旧代次变 stale 但不硬取消）。
  Task<Expected<TransportSnapshot>> scrub_advance(std::chrono::nanoseconds position,
                                                  TimePoint at = now());

  // scrub 落定：调用 EpochSource::settle() 作废早于 current 的过程代次，保留当前代次。
  Task<TransportSnapshot> scrub_settle(TokenAdmission& admission, TimePoint at = now());

  // 速率变化是参数突变：先在 at 处结算旧速率，再以新速率重锚并刷新代次。
  Task<Expected<TransportSnapshot>> set_speed(double speed, TokenAdmission& admission,
                                              TimePoint at = now());

  // 名义推进，仅保留给导出等离线路径；播放态由位置查询代替。
  Task<TransportSnapshot> advance(std::chrono::nanoseconds elapsed);

  // 播放态位置（单调时钟求值）；暂停/停止时返回冻结的播放头。
  Task<TransportSnapshot> position(TimePoint at) const;
  Task<TransportSnapshot> snapshot(TimePoint at = now()) const;

  // 原子快照可供 token 取消路径跨线程读取，不经过 control strand。
  std::uint64_t epoch() const noexcept { return epochs_.current(); }
  CancelView cancel_view() const noexcept { return epochs_.view(); }

 private:
  TransportSnapshot snapshot_at(TimePoint at) const noexcept;
  std::chrono::nanoseconds position_at(TimePoint at) const noexcept;

  SerialExecutor& executor_;
  EpochSource epochs_;
  TransportState state_ = TransportState::stopped;
  std::chrono::nanoseconds playhead_{0};
  double speed_ = 1.0;
  long double subnanoseconds_ = 0;
  // 锚点：播放态下 playhead_ 是 at 时刻的位置，之后按速率线性外推。
  TimePoint anchor_now_{};
  bool anchored_ = false;
};


}  // namespace mediaflow::core
