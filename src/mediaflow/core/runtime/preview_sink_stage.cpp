// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/preview_sink_stage.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/callback_awaiter.hpp"
#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/runtime/run_on.hpp"

namespace mediaflow::core {

namespace {

constexpr std::chrono::steady_clock::time_point kNoDeadline{};
// 提前到达时的直接上屏容差：提前不超过 1ms 视为准点，避免频繁超短定时唤醒。
constexpr std::chrono::nanoseconds kEarlyPresentTolerance = std::chrono::milliseconds(1);
// 单次异步定时等待的最长切片：醒来后重查主时钟，既能及时吸收未来音频主时钟的
// 微小漂移，也避免长睡导致外部状态感知迟钝。
constexpr std::chrono::nanoseconds kMaxWaitSlice = std::chrono::milliseconds(15);
// 上屏耗时提前量补偿上限：防止偶发卡顿把后续呈现时间算偏。
constexpr std::chrono::nanoseconds kMaxLatencyCompensation = std::chrono::milliseconds(10);

}  // namespace

struct PreviewSinkStage::PendingItem {
  VideoToken token;
  FrameRef frame;
  std::shared_ptr<CallbackAwaiter> done;
  VideoResult outcome;
};

struct PreviewSinkStage::PacerState {
  mutable std::mutex mutex;
  PreviewSinkStage* owner = nullptr;
  std::map<TokenId, std::shared_ptr<PendingItem>> pending;
  TimerExecutor::Handle timer_handle;
  std::uint64_t timer_generation = 0;
  bool driving = false;
  bool aborted = false;
};

namespace {

Task<void> run_drive_on_strand(std::function<void()> fn) {
  fn();
  co_return;
}

}  // namespace

PreviewSinkStage::PreviewSinkStage(std::string_view name, Executor& executor,
                                   IFramePresenter& presenter, NowFn now, TimerExecutor* timer)
    : VideoStage(name, executor),
      presenter_(presenter),
      now_(std::move(now)),
      timer_(timer),
      state_(std::make_shared<PacerState>()) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  state_->owner = this;
}

PreviewSinkStage::~PreviewSinkStage() {
  abort();
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->owner = nullptr;
}

bool PreviewSinkStage::late(const VideoToken& token) const {
  return token.context.deadline != kNoDeadline && now_() > token.context.deadline;
}

std::size_t PreviewSinkStage::pending_count() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->pending.size();
}

void PreviewSinkStage::abort() noexcept {
  std::vector<std::shared_ptr<PendingItem>> cancelled_items;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->aborted = true;
    ++state_->timer_generation;
    state_->timer_handle.cancel();
    cancelled_items.reserve(state_->pending.size());
    for (auto& [id, item] : state_->pending) {
      cancelled_items.push_back(std::move(item));
    }
    state_->pending.clear();
  }
  for (const auto& item : cancelled_items) {
    item->outcome = VideoResult::cancelled();
    item->done->complete();
  }
}

void PreviewSinkStage::notify_clock_changed() noexcept {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted || state_->owner == nullptr) {
      return;
    }
    ++state_->timer_generation;
    state_->timer_handle.cancel();
    if (state_->pending.empty()) {
      return;
    }
  }
  schedule_drive_on_executor();
}

void PreviewSinkStage::schedule_drive_on_executor() noexcept {
  std::weak_ptr<PacerState> weak = state_;
  dispatch_on(executor(), run_drive_on_strand([weak]() {
                if (auto state = weak.lock()) {
                  PreviewSinkStage* owner = nullptr;
                  {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->aborted || state->owner == nullptr) {
                      return;
                    }
                    owner = state->owner;
                  }
                  owner->drive_paced();
                }
              }));
}

void PreviewSinkStage::drive_paced() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted || state_->driving) {
      return;
    }
    state_->driving = true;
  }

  for (;;) {
    std::shared_ptr<PendingItem> front;
    bool aborted = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      aborted = state_->aborted;
      if (aborted || state_->pending.empty()) {
        ++state_->timer_generation;
        state_->timer_handle.cancel();
        state_->driving = false;
        return;
      }
      front = state_->pending.begin()->second;
    }

    const VideoToken& token = front->token;
    const IMediaClock* clock = token.context.clock;
    const MediaClockSnapshot snap = clock->snapshot();

    // 1. 代次失效、外部取消或主时钟已切到其他代次：立即弹出取消并释放槽位。
    if (token.cancelled() || snap.epoch != token.context.epoch) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      front->outcome = VideoResult::cancelled();
      front->done->complete();
      continue;
    }

    // 2. 暂停态：保留队列中已预渲染的未来帧但不上屏，取消定时器静默等待；
    //    resume 后由 notify_clock_changed() 唤醒零延迟续播；
    //    seek/stop 会递增 epoch 并唤醒走上面分支清空释放槽位。
    if (!snap.running) {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->timer_generation;
      state_->timer_handle.cancel();
      state_->driving = false;
      return;
    }

    // 3. 维护同代次单调游标；乱序晚到的更旧序号帧直接跳过，不倒回画面。
    if (!has_presented_in_epoch_ || presented_epoch_ != token.context.epoch) {
      presented_epoch_ = token.context.epoch;
      has_presented_in_epoch_ = false;
    } else if (token.context.id <= last_presented_id_) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      ++skipped_;
      front->outcome = VideoResult::skipped();
      front->done->complete();
      continue;
    }

    // 4. 严重迟到：直接跳过上屏，释放槽位让流水线快进追赶主时钟。
    if (token.context.late_drop_threshold.count() > 0 &&
        (snap.playhead - token.timeline_ts) > token.context.late_drop_threshold) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pending.erase(token.context.id);
      }
      ++skipped_;
      front->outcome = VideoResult::skipped();
      front->done->complete();
      continue;
    }

    // 5. 提前到达：仅对队头挂短切片异步定时器；醒来后重查主时钟以兼容漂移/变速/暂停。
    const std::chrono::nanoseconds compensation =
        std::min(present_latency_, kMaxLatencyCompensation);
    const std::chrono::nanoseconds lead = token.timeline_ts - (snap.playhead + compensation);
    if (lead > kEarlyPresentTolerance && timer_ != nullptr) {
      const double speed = snap.speed > 0.0 ? snap.speed : 1.0;
      const auto scaled_wait = std::chrono::nanoseconds{static_cast<std::int64_t>(
          static_cast<long double>(lead.count()) / speed)};
      const std::chrono::nanoseconds wait =
          std::clamp(scaled_wait, kEarlyPresentTolerance, kMaxWaitSlice);

      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->aborted) {
        state_->driving = false;
        return;
      }
      const std::uint64_t gen = ++state_->timer_generation;
      state_->timer_handle.cancel();
      std::weak_ptr<PacerState> weak = state_;
      state_->timer_handle = timer_->schedule_after(wait, [weak, gen]() {
        if (auto state = weak.lock()) {
          PreviewSinkStage* owner = nullptr;
          {
            std::lock_guard<std::mutex> inner(state->mutex);
            if (state->aborted || state->owner == nullptr || state->timer_generation != gen) {
              return;
            }
            owner = state->owner;
          }
          owner->drive_paced();
        }
      });
      state_->driving = false;
      return;
    }

    // 6. 准点到达：弹出队头并同步上屏，然后唤醒对应协程释放槽位，继续评估下一帧。
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->pending.erase(token.context.id);
      ++state_->timer_generation;
      state_->timer_handle.cancel();
    }

    const std::chrono::steady_clock::time_point present_started = now_();
    PhaseTimer present(metrics());
    const Status presented = presenter_.present(token, front->frame);
    present.record(WaitPhase::present, name(), token.context);

    if (!presented.ok()) {
      front->outcome = VideoResult::failed(StageError::execution_failed);
    } else {
      present_latency_ =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now_() - present_started);
      presented_epoch_ = token.context.epoch;
      last_presented_id_ = token.context.id;
      has_presented_in_epoch_ = true;
      ++presented_;
      front->outcome = VideoResult::success(std::move(front->frame));
    }
    front->done->complete();
  }
}

Task<VideoResult> PreviewSinkStage::on_execute(const VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }

  // 已作废的代次：不拉上游、不呈现，token 以取消结果正常收尾。
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  const std::chrono::steady_clock::time_point started = now_();

  // 入口已迟到：不拉上游，直接归还槽位。
  if (late(token)) {
    ++skipped_;
    co_return VideoResult::skipped();
  }

  VideoResult upstream = co_await execute_input(0, token);
  co_return co_await consume_on_executor(token, std::move(upstream), started);
}

Task<VideoResult> PreviewSinkStage::consume(const VideoToken& token, VideoResult upstream) {
  return run_on<VideoResult>(executor(), token, name(), metrics(),
                             [this, &token, res = std::move(upstream)]() mutable -> Task<VideoResult> {
                               {
                                 std::lock_guard<std::mutex> lock(state_->mutex);
                                 if (state_->aborted) {
                                   co_return VideoResult::cancelled();
                                 }
                               }
                               const std::chrono::steady_clock::time_point started = now_();
                               co_return co_await consume_on_executor(token, std::move(res), started);
                             });
}

Task<VideoResult> PreviewSinkStage::consume_on_executor(
    const VideoToken& token, VideoResult upstream, std::chrono::steady_clock::time_point started) {
  if (upstream.status != StageStatus::ok) {
    if (upstream.status == StageStatus::skipped) {
      ++skipped_;
    }
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return VideoResult::missing();
  }

  // 等上游期间被 seek 作废或超时：都不呈现。
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (late(token)) {
    ++skipped_;
    co_return VideoResult::skipped();
  }

  // 直通模式：无主时钟或显式立即呈现（如暂停态单帧 seek 刷新）。
  if (token.context.clock == nullptr || token.context.immediate_present) {
    PhaseTimer present(metrics());
    const Status presented = presenter_.present(token, upstream.frame);
    present.record(WaitPhase::present, name(), token.context);
    if (!presented.ok()) {
      co_return VideoResult::failed(StageError::execution_failed);
    }

    present_latency_ = std::chrono::duration_cast<std::chrono::nanoseconds>(now_() - started);
    ++presented_;
    co_return upstream;
  }

  // 流水线节律模式：入有序待呈队列，由主时钟节律唤醒消费。
  auto item = std::make_shared<PendingItem>();
  item->token = token;
  item->frame = std::move(upstream.frame);
  item->done = std::make_shared<CallbackAwaiter>(&executor());

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->aborted) {
      co_return VideoResult::cancelled();
    }
    const auto [it, inserted] = state_->pending.try_emplace(token.context.id, item);
    if (!inserted) {
      co_return VideoResult::failed(StageError::invalid_flow);
    }
  }

  drive_paced();
  co_await *item->done;
  co_return std::move(item->outcome);
}

}  // namespace mediaflow::core
