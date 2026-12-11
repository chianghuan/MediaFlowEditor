// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 播放输出汇点（RenderPlan 管线末端，经 run_on 切回 present strand 执行）。
//
// 两种工作模式：
// 1. 直通模式（token.context.clock == nullptr 或 immediate_present == true）：
//    上游合成完成后立即呈现；token 超过截止时间时跳过呈现并归还槽位。
//    用于离线/单元测试与暂停态单帧刷新（seek）。
// 2. 流水线节律模式（token.context.clock != nullptr && !immediate_present）：
//    允许多个上游 token 并发进入流水线提前解码/合成；本汇点按 token.context.id
//    保序暂存（上限天然受 TokenAdmission 槽位数约束），仅对队头对照主时钟
//    （IMediaClock，当前为墙钟、未来可无缝替换为音频主时钟）卡点呈现：
//      - 提前到达：通过 TimerExecutor 短切片异步等待（不阻塞 strand），醒来重查时钟；
//      - 准点到达：调用 presenter_.present()，返回并立即释放槽位驱动下一帧；
//      - 严重迟到：跳过呈现返回 skipped，立即释放槽位追帧；
//      - 暂停（!clock.running）：取消定时器、保留队列中已预渲染帧不上屏，resume 零延迟续播；
//      - seek/stop（epoch 变更或 abort）：立刻清空队列以 cancelled 唤醒全部等待帧。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/executor/timer_executor.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/video_result.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

class PreviewSink final {
 public:
  // 可注入的单调时钟，仅用于截止时间与延迟测量；默认 steady_clock::now。
  using NowFn = std::function<std::chrono::steady_clock::time_point()>;

  PreviewSink(std::string_view name, Executor& executor, IFramePresenter& presenter,
              NowFn now = {}, TimerExecutor* timer = nullptr);
  ~PreviewSink();

  PreviewSink(const PreviewSink&) = delete;
  PreviewSink& operator=(const PreviewSink&) = delete;

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }

  void set_metrics(Metrics* metrics) noexcept {
    metrics_.store(metrics, std::memory_order_release);
  }
  Metrics* metrics() const noexcept { return metrics_.load(std::memory_order_acquire); }

  // 控制面在主时钟状态变化（play / pause / seek / stop / set_speed）后调用：
  // 线程安全，立即取消当前定时器并在本汇点 strand 上重新评估待呈队头。
  void notify_clock_changed() noexcept;

  // 停机/拆除前调用：立刻取消定时器并以 cancelled 唤醒所有挂起的待呈帧，释放槽位。
  void abort() noexcept;

  // 消费已算出的上游帧结果（经 run_on 治理切到 executor_，支持取消、节律与上屏耗时埋点）。
  Task<VideoResult> consume(const VideoToken& token, VideoResult upstream);

  // 最近一次成功呈现的耗时；skipped / cancelled / 失败不更新该值。
  std::chrono::nanoseconds present_latency() const noexcept { return present_latency_; }
  std::size_t presented() const noexcept { return presented_; }
  std::size_t skipped() const noexcept { return skipped_; }
  std::size_t pending_count() const noexcept;

 private:
  struct PendingItem;
  struct PacerState;

  bool late(const VideoToken& token) const;
  Task<VideoResult> consume_on_executor(const VideoToken& token, VideoResult upstream,
                                        std::chrono::steady_clock::time_point started);
  void drive_paced();
  void schedule_drive_on_executor() noexcept;

  std::string name_;
  Executor& executor_;
  std::atomic<Metrics*> metrics_{nullptr};
  IFramePresenter& presenter_;
  NowFn now_;
  TimerExecutor* timer_ = nullptr;
  std::shared_ptr<PacerState> state_;
  std::chrono::nanoseconds present_latency_{0};
  std::size_t presented_ = 0;
  std::size_t skipped_ = 0;
  std::uint64_t presented_epoch_ = 0;
  TokenId last_presented_id_ = 0;
  bool has_presented_in_epoch_ = false;
};

}  // namespace mediaflow::core
