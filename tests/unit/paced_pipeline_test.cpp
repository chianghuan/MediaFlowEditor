// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/executor/timer_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/media_clock.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::EpochSource;
using mediaflow::core::Executor;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFramePresenter;
using mediaflow::core::IMediaClock;
using mediaflow::core::InlineExecutor;
using mediaflow::core::MediaClockSnapshot;
using mediaflow::core::OutputKind;
using mediaflow::core::PreviewSinkStage;
using mediaflow::core::SerialExecutor;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::TimerExecutor;
using mediaflow::core::TokenAdmission;
using mediaflow::core::TokenId;
using mediaflow::core::TokenPump;
using mediaflow::core::TokenPumpConfig;
using mediaflow::core::VideoFlow;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoStage;
using mediaflow::core::VideoToken;
using mediaflow::core::WallMediaClock;
using mediaflow::test::wait_on;

// 确定性可控主时钟：单测可精确推进 playhead、切换暂停/运行与代次，不依赖墙钟抖动。
class ManualMediaClock final : public IMediaClock {
 public:
  void set(std::chrono::nanoseconds playhead, bool running = true, std::uint64_t epoch = 0,
           double speed = 1.0) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.playhead = playhead;
    snapshot_.running = running;
    snapshot_.epoch = epoch;
    snapshot_.speed = speed;
  }

  MediaClockSnapshot snapshot() const noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
  }

 private:
  mutable std::mutex mutex_;
  MediaClockSnapshot snapshot_{};
};

class SimpleSourceStage final : public VideoStage {
 public:
  explicit SimpleSourceStage(Executor& executor)
      : VideoStage("simple-source", executor), pool_(byte_buffer_traits(sizeof(int)), 16) {}

  std::size_t executed() const noexcept { return executed_.load(std::memory_order_acquire); }

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    executed_.fetch_add(1, std::memory_order_release);
    BufferHandle handle = pool_.acquire();
    co_return VideoResult::success(FrameRef(std::move(handle)));
  }

 private:
  FrameBufferPool pool_;
  std::atomic<std::size_t> executed_{0};
};

// 模拟后半段重算力 Stage（如 ColorConvert / Compositor）：验证 expired_for_playback() 早停短路。
class EarlyDropPassStage final : public VideoStage {
 public:
  explicit EarlyDropPassStage(Executor& executor) : VideoStage("early-drop-pass", executor) {}

  std::size_t processed() const noexcept { return processed_.load(std::memory_order_acquire); }

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    VideoResult upstream = co_await execute_input(0, token);
    if (upstream.status != StageStatus::ok) {
      co_return upstream;
    }
    if (token.expired_for_playback()) {
      co_return VideoResult::skipped();
    }
    processed_.fetch_add(1, std::memory_order_release);
    co_return upstream;
  }

 private:
  std::atomic<std::size_t> processed_{0};
};

class SyncRecordingPresenter final : public IFramePresenter {
 public:
  Status present(const VideoToken& token, const FrameRef&) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      presented_ids_.push_back(token.context.id);
      presented_ts_.push_back(token.timeline_ts);
    }
    cv_.notify_all();
    return {};
  }

  bool wait_count(std::size_t count,
                  std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this, count] { return presented_ids_.size() >= count; });
  }

  std::vector<TokenId> ids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return presented_ids_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<TokenId> presented_ids_;
  std::vector<std::chrono::nanoseconds> presented_ts_;
};

struct CompletionCounter {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::pair<TokenId, StageStatus>> finished;

  void record(TokenId id, StageStatus status) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      finished.emplace_back(id, status);
    }
    cv.notify_all();
  }

  bool wait_for(std::size_t count,
                std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this, count] { return finished.size() >= count; });
  }
};

Task<void> run_and_record(VideoFlow& flow, VideoToken token, CompletionCounter& counter) {
  const TokenId id = token.context.id;
  VideoResult result = co_await flow.execute(token);
  counter.record(id, result.status);
  co_return;
}

template <class Pred>
bool wait_until_true(Pred&& pred,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

}  // namespace

TEST(PacedPipeline, WallMediaClockAdvancesScalesAndFreezes) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(10)};
  WallMediaClock clock([&fake_now] { return fake_now; });

  clock.update(std::chrono::milliseconds(100), 2.0, 3, true, fake_now);
  fake_now += std::chrono::milliseconds(50);
  const MediaClockSnapshot running = clock.snapshot();
  EXPECT_TRUE(running.running);
  EXPECT_EQ(running.epoch, std::uint64_t{3});
  EXPECT_EQ(running.playhead, std::chrono::milliseconds(200));

  // 暂停冻结：时间继续前进，playhead 保持不变。
  clock.update(running.playhead, 2.0, 3, false, fake_now);
  fake_now += std::chrono::milliseconds(500);
  const MediaClockSnapshot paused = clock.snapshot();
  EXPECT_FALSE(paused.running);
  EXPECT_EQ(paused.playhead, std::chrono::milliseconds(200));
}

TEST(PacedPipeline, PreviewSinkOrdersOutOfOrderFramesAndPacesByClock) {
  ThreadPoolExecutor pool(2, "paced-order");
  SerialExecutor present(pool);
  TimerExecutor timer(present, "paced-order-tmr");
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  clock.set(std::chrono::milliseconds(0), true, 1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(present);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", present, presenter,
                                                   PreviewSinkStage::NowFn{}, &timer);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  CompletionCounter counter;
  auto make_token = [&](TokenId id, std::chrono::milliseconds ts) {
    VideoToken t;
    t.context.id = id;
    t.context.epoch = 1;
    t.context.clock = &clock;
    t.timeline_ts = ts;
    return t;
  };

  // 刻意乱序送入：先到帧 2（80ms）、再帧 1（40ms）、最后帧 0（0ms）。
  mediaflow::core::dispatch_on(present, run_and_record(built.flow, make_token(2, std::chrono::milliseconds(80)), counter));
  mediaflow::core::dispatch_on(present, run_and_record(built.flow, make_token(1, std::chrono::milliseconds(40)), counter));
  mediaflow::core::dispatch_on(present, run_and_record(built.flow, make_token(0, std::chrono::milliseconds(0)), counter));

  // 0ms 时只应上屏第 0 帧，第 1、2 帧留在待呈队列等时钟。
  ASSERT_TRUE(presenter.wait_count(1));
  ASSERT_TRUE(wait_until_true([&sink] { return sink.pending_count() == 2; }));
  const std::vector<TokenId> after_first = presenter.ids();
  ASSERT_EQ(after_first.size(), std::size_t{1});
  EXPECT_EQ(after_first[0], TokenId{0});

  // 推进主时钟到 40ms：第 1 帧上屏，第 2 帧仍等待。
  clock.set(std::chrono::milliseconds(40), true, 1);
  sink.notify_clock_changed();
  ASSERT_TRUE(presenter.wait_count(2));
  ASSERT_TRUE(wait_until_true([&sink] { return sink.pending_count() == 1; }));
  const std::vector<TokenId> after_second = presenter.ids();
  ASSERT_EQ(after_second.size(), std::size_t{2});
  EXPECT_EQ(after_second[1], TokenId{1});

  // 推进主时钟到 80ms：第 2 帧上屏，全部完成。
  clock.set(std::chrono::milliseconds(80), true, 1);
  sink.notify_clock_changed();
  ASSERT_TRUE(presenter.wait_count(3));
  ASSERT_TRUE(counter.wait_for(3));
  EXPECT_EQ(sink.pending_count(), std::size_t{0});

  const std::vector<TokenId> presented = presenter.ids();
  ASSERT_EQ(presented.size(), std::size_t{3});
  EXPECT_EQ(presented[0], TokenId{0});
  EXPECT_EQ(presented[1], TokenId{1});
  EXPECT_EQ(presented[2], TokenId{2});
}

TEST(PacedPipeline, PreviewSinkPauseHoldsFutureFramesAndResumeContinuesWithoutNewEpoch) {
  ThreadPoolExecutor pool(2, "paced-pause");
  SerialExecutor present(pool);
  TimerExecutor timer(present, "paced-pause-tmr");
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  clock.set(std::chrono::milliseconds(0), true, 1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(present);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", present, presenter,
                                                   PreviewSinkStage::NowFn{}, &timer);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  CompletionCounter counter;
  VideoToken future_frame;
  future_frame.context.id = 1;
  future_frame.context.epoch = 1;
  future_frame.context.clock = &clock;
  future_frame.timeline_ts = std::chrono::milliseconds(30);
  mediaflow::core::dispatch_on(present, run_and_record(built.flow, future_frame, counter));

  ASSERT_TRUE(wait_until_true([&sink] { return sink.pending_count() == 1; }));

  // 暂停：即便主时钟数值后来到 30ms（若仍未运行），也不应把未来帧刷上屏。
  clock.set(std::chrono::milliseconds(0), false, 1);
  sink.notify_clock_changed();
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  EXPECT_EQ(presenter.ids().size(), std::size_t{0});
  EXPECT_EQ(sink.pending_count(), std::size_t{1});

  // 恢复（同 epoch = 1）并到达 30ms：已预渲染帧直接上屏。
  clock.set(std::chrono::milliseconds(30), true, 1);
  sink.notify_clock_changed();
  ASSERT_TRUE(presenter.wait_count(1));
  ASSERT_TRUE(counter.wait_for(1));
  const std::vector<TokenId> resumed = presenter.ids();
  ASSERT_EQ(resumed.size(), std::size_t{1});
  EXPECT_EQ(resumed[0], TokenId{1});
}

TEST(PacedPipeline, PreviewSinkSeekCancelsPendingFramesImmediately) {
  ThreadPoolExecutor pool(2, "paced-seek");
  SerialExecutor present(pool);
  TimerExecutor timer(present, "paced-seek-tmr");
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  EpochSource epochs;
  const std::uint64_t epoch1 = epochs.current();
  clock.set(std::chrono::milliseconds(0), true, epoch1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(present);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", present, presenter,
                                                   PreviewSinkStage::NowFn{}, &timer);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  CompletionCounter counter;
  for (TokenId id = 1; id <= 3; ++id) {
    VideoToken t;
    t.context.id = id;
    t.context.epoch = epoch1;
    t.context.cancel = epochs.view();
    t.context.clock = &clock;
    t.timeline_ts = std::chrono::milliseconds(id * 100);
    mediaflow::core::dispatch_on(present, run_and_record(built.flow, t, counter));
  }
  ASSERT_TRUE(wait_until_true([&sink] { return sink.pending_count() == 3; }));

  // 触发 seek：抬高 epoch 并通知汇点，3 个挂起未来帧必须立刻全部 cancelled 释放。
  TokenAdmission dummy_admission(4);
  const std::uint64_t epoch2 = epochs.seek(dummy_admission);
  clock.set(std::chrono::milliseconds(500), true, epoch2);
  sink.notify_clock_changed();

  ASSERT_TRUE(counter.wait_for(3));
  EXPECT_EQ(sink.pending_count(), std::size_t{0});
  EXPECT_EQ(presenter.ids().size(), std::size_t{0});
  for (const auto& [id, status] : counter.finished) {
    (void)id;
    EXPECT_EQ(status, StageStatus::cancelled);
  }
}

TEST(PacedPipeline, LateFramesShortCircuitAfterDecodeAndAllowSkipToGap) {
  InlineExecutor executor;
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  // 当前主时钟已经在 300ms。
  clock.set(std::chrono::milliseconds(300), true, 1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(executor);
  auto& heavy = builder.add_stage<EarlyDropPassStage>(executor);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", executor, presenter);
  ASSERT_EQ(builder.connect(source, heavy), FlowError::none);
  ASSERT_EQ(builder.connect(heavy, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  // 严重迟到帧（id=0 @ 100ms，落后 200ms > 60ms 阈值）：
  // 上游解码阶段仍执行（维持参考链），但后半段 heavy 与 sink 均早停跳过。
  VideoToken stale_frame;
  stale_frame.context.id = 0;
  stale_frame.context.epoch = 1;
  stale_frame.context.clock = &clock;
  stale_frame.context.late_drop_threshold = std::chrono::milliseconds(60);
  stale_frame.timeline_ts = std::chrono::milliseconds(100);
  EXPECT_EQ(wait_on(executor, built.flow.execute(stale_frame)).status, StageStatus::skipped);
  EXPECT_EQ(source.executed(), std::size_t{1});
  EXPECT_EQ(heavy.processed(), std::size_t{0});
  EXPECT_EQ(presenter.ids().size(), std::size_t{0});

  // skip_to 跳号直接发 id=5 @ 300ms：不死等 1..4，立即处理并上屏。
  VideoToken caught_up;
  caught_up.context.id = 5;
  caught_up.context.epoch = 1;
  caught_up.context.clock = &clock;
  caught_up.context.late_drop_threshold = std::chrono::milliseconds(60);
  caught_up.timeline_ts = std::chrono::milliseconds(300);
  EXPECT_EQ(wait_on(executor, built.flow.execute(caught_up)).status, StageStatus::ok);
  EXPECT_EQ(source.executed(), std::size_t{2});
  EXPECT_EQ(heavy.processed(), std::size_t{1});
  const std::vector<TokenId> caught_ids = presenter.ids();
  ASSERT_EQ(caught_ids.size(), std::size_t{1});
  EXPECT_EQ(caught_ids[0], TokenId{5});
}

TEST(PacedPipeline, ImmediatePresentBypassesClockWhilePaused) {
  InlineExecutor executor;
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  clock.set(std::chrono::milliseconds(0), false, 1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(executor);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", executor, presenter);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  VideoToken refresh;
  refresh.context.id = 7;
  refresh.context.epoch = 1;
  refresh.context.clock = &clock;
  refresh.context.immediate_present = true;
  refresh.timeline_ts = std::chrono::milliseconds(500);
  EXPECT_EQ(wait_on(executor, built.flow.execute(refresh)).status, StageStatus::ok);
  const std::vector<TokenId> refreshed_ids = presenter.ids();
  ASSERT_EQ(refreshed_ids.size(), std::size_t{1});
  EXPECT_EQ(refreshed_ids[0], TokenId{7});
}

TEST(PacedPipeline, SlotDrivenPipelineRefillsImmediatelyUponConsumption) {
  ThreadPoolExecutor pool(2, "paced-loop");
  SerialExecutor decode(pool);
  SerialExecutor present(pool);
  TimerExecutor timer(present, "paced-loop-tmr");
  SyncRecordingPresenter presenter;
  ManualMediaClock clock;
  clock.set(std::chrono::milliseconds(0), true, 1);

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<SimpleSourceStage>(decode);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", present, presenter,
                                                   PreviewSinkStage::NowFn{}, &timer);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);
  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  constexpr std::size_t kSlots = 4;
  constexpr TokenId kTotalFrames = 6;
  TokenAdmission admission(kSlots);
  FixedIntervalClock fps_clock(25);  // 40ms / 帧

  std::mutex pump_mutex;
  TokenPump* pump_ptr = nullptr;

  auto run_slot = [&](VideoToken token, TokenAdmission::Slot slot) {
    mediaflow::core::dispatch_on(
        decode,
        [](VideoFlow& flow, VideoToken t, TokenAdmission::Slot s, std::mutex& mu,
           TokenPump*& pump_ref) -> Task<void> {
          (void)co_await flow.execute(t);
          s.release();
          // 消费归还槽位后立刻驱动下一帧进入流水线（最多发到 kTotalFrames）。
          std::lock_guard<std::mutex> lock(mu);
          if (pump_ref != nullptr && pump_ref->next_index() < kTotalFrames) {
            pump_ref->pump();
          }
          co_return;
        }(built.flow, std::move(token), std::move(slot), pump_mutex, pump_ptr));
  };

  TokenPump pump(admission, fps_clock, run_slot);
  {
    std::lock_guard<std::mutex> lock(pump_mutex);
    pump_ptr = &pump;
  }

  TokenPumpConfig config;
  config.output_kind = OutputKind::playback;
  config.epoch = 1;
  config.deadline_budget = std::chrono::nanoseconds{-1};
  config.media_clock = &clock;
  config.warmup_fill_all = true;

  // 起播预填 4 个槽位：帧 0 在 0ms 立即上屏并立刻补发帧 4，
  // 此时流水线始终保持 4 帧（帧 1、2、3、4）在待呈队列预热待命！
  EXPECT_EQ(pump.start(config), kSlots);
  ASSERT_TRUE(presenter.wait_count(1));
  ASSERT_TRUE(wait_until_true([&] { return sink.pending_count() == kSlots; }));
  EXPECT_EQ(source.executed(), std::size_t{5});  // 帧 0 已消费，帧 1..4 已提前解码完毕

  // 推进主时钟到 40ms：帧 1 上屏、归还槽位、立刻触发第 6 帧（帧 5）进入流水线。
  clock.set(std::chrono::milliseconds(40), true, 1);
  sink.notify_clock_changed();
  ASSERT_TRUE(presenter.wait_count(2));
  ASSERT_TRUE(wait_until_true([&] { return source.executed() == std::size_t{6}; }));

  // 依次推进主时钟消费剩余帧 2..5。
  for (std::size_t frame = 2; frame < kTotalFrames; ++frame) {
    clock.set(std::chrono::milliseconds(frame * 40), true, 1);
    sink.notify_clock_changed();
    ASSERT_TRUE(presenter.wait_count(frame + 1));
  }

  ASSERT_TRUE(wait_until_true([&] { return admission.in_flight() == 0; }));
  const std::vector<TokenId> ids = presenter.ids();
  ASSERT_EQ(ids.size(), std::size_t{kTotalFrames});
  for (TokenId i = 0; i < kTotalFrames; ++i) {
    EXPECT_EQ(ids[i], i);
  }
}
