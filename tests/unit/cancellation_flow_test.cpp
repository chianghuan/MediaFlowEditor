// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/effect_stage.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/export_sink_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::EffectStage;
using mediaflow::core::EpochSource;
using mediaflow::core::ExportSinkStage;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::VideoFlow;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFrameCommitter;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::OrderedLayers;
using mediaflow::core::PreviewSinkStage;
using mediaflow::core::VideoStage;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenAdmission;
using mediaflow::core::TokenId;
using mediaflow::core::TokenPump;
using mediaflow::core::TokenPumpConfig;
using mediaflow::core::TrackId;
using mediaflow::core::TrackResult;
using mediaflow::test::wait_on;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 32);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

class CountingSourceStage final : public VideoStage {
 public:
  CountingSourceStage(std::string_view name, mediaflow::core::Executor& executor)
      : VideoStage(name, executor) {}

  std::size_t calls = 0;

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    ++calls;
    co_return VideoResult::success(make_frame(1));
  }
};

// 在自身执行期间执行硬 seek，模拟「token 已启动后被 seek 作废」。
class EpochAdvancingSourceStage final : public VideoStage {
 public:
  EpochAdvancingSourceStage(std::string_view name, mediaflow::core::Executor& executor,
                            EpochSource& epochs, TokenAdmission& admission)
      : VideoStage(name, executor), epochs_(epochs), admission_(admission) {}

  std::size_t calls = 0;

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    ++calls;
    epochs_.seek(admission_);
    co_return VideoResult::success(make_frame(2));
  }

 private:
  EpochSource& epochs_;
  TokenAdmission& admission_;
};

class RecordingEffectStage final : public EffectStage {
 public:
  using EffectStage::EffectStage;

  std::size_t render_calls = 0;

 protected:
  Task<VideoResult> on_render(const VideoToken&, const std::vector<TrackResult>&, const OrderedLayers&,
                              const mediaflow::core::EffectParams*) override {
    ++render_calls;
    co_return VideoResult::success(make_frame(99));
  }
};

class RecordingPresenter final : public IFramePresenter {
 public:
  std::vector<TokenId> ids;

  Status present(const VideoToken& token, const FrameRef&) override {
    ids.push_back(token.context.id);
    return {};
  }
};

class RecordingCommitter final : public IFrameCommitter {
 public:
  Status commit(const VideoToken& token, const FrameRef&) override {
    ids.push_back(token.context.id);
    return {};
  }

  std::vector<TokenId> ids;
};

struct PreviewChain {
  VideoFlow flow;
  VideoStage* source = nullptr;
  bool built = false;
};

PreviewChain build_preview_chain(InlineExecutor& executor, RecordingPresenter& presenter,
                                 bool advance_epoch, EpochSource& epochs,
                                 TokenAdmission& admission) {
  VideoFlowBuilder builder;
  VideoStage& source =
      advance_epoch
          ? static_cast<VideoStage&>(builder.add_stage<EpochAdvancingSourceStage>(
                "source", executor, epochs, admission))
          : static_cast<VideoStage&>(builder.add_stage<CountingSourceStage>("source", executor));
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", executor, presenter);
  const bool wired = builder.connect(source, sink) == FlowError::none &&
                     builder.set_output(sink) == FlowError::none;

  auto built = builder.build();

  PreviewChain chain;
  chain.built = wired && built.ok();
  if (chain.built) {
    chain.flow = std::move(built.flow);
    chain.source = &source;
  }
  return chain;
}

struct EffectChain {
  VideoFlow flow;
  RecordingEffectStage* effect = nullptr;
  EpochAdvancingSourceStage* advancing = nullptr;
  CountingSourceStage* plain = nullptr;
  bool built = false;
};

EffectChain build_effect_chain(InlineExecutor& executor, EpochSource& epochs,
                               TokenAdmission& admission) {
  VideoFlowBuilder builder;
  auto& advancing =
      builder.add_stage<EpochAdvancingSourceStage>("track-0", executor, epochs, admission);
  auto& plain = builder.add_stage<CountingSourceStage>("track-1", executor);
  auto& effect = builder.add_stage<RecordingEffectStage>("effect", executor,
                                                         std::vector<TrackId>{0, 1});

  const bool wired = builder.connect(advancing, effect) == FlowError::none &&
                     builder.connect(plain, effect) == FlowError::none &&
                     builder.set_output(effect) == FlowError::none;

  auto built = builder.build();

  EffectChain chain;
  chain.built = wired && built.ok();
  if (chain.built) {
    chain.flow = std::move(built.flow);
    chain.effect = &effect;
    chain.advancing = &advancing;
    chain.plain = &plain;
  }
  return chain;
}

struct ExportChain {
  VideoFlow flow;
  ExportSinkStage* sink = nullptr;
  bool built = false;
};

ExportChain build_export_chain(InlineExecutor& executor, RecordingCommitter& committer,
                               TokenId first_token_id = 0,
                               std::chrono::nanoseconds last_committed_ts = {},
                               bool has_committed = false) {
  VideoFlowBuilder builder;
  auto& source = builder.add_stage<CountingSourceStage>("source", executor);
  auto& sink = builder.add_stage<ExportSinkStage>("export", executor, committer, first_token_id,
                                                  last_committed_ts, has_committed);
  const bool wired = builder.connect(source, sink) == FlowError::none &&
                     builder.set_output(sink) == FlowError::none;

  auto built = builder.build();

  ExportChain chain;
  chain.built = wired && built.ok();
  if (chain.built) {
    chain.flow = std::move(built.flow);
    chain.sink = &sink;
  }
  return chain;
}

VideoToken make_token(EpochSource& epochs, std::uint64_t epoch) {
  VideoToken token;
  token.context.epoch = epoch;
  token.context.cancel = epochs.view();
  return token;
}

}  // namespace

TEST(Cancellation, PreCancelledTokenSkipsWholeChain) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  RecordingPresenter presenter;
  PreviewChain chain = build_preview_chain(executor, presenter, false, epochs, admission);
  ASSERT_TRUE(chain.built);

  VideoToken token = make_token(epochs, 0);  // 已落后于当前代次 1

  const VideoResult result = wait_on(executor, chain.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::cancelled);
  EXPECT_EQ(static_cast<CountingSourceStage*>(chain.source)->calls, static_cast<std::size_t>(0));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(Cancellation, SoftStaleTokenStillRunsAndPresents) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  RecordingPresenter presenter;
  PreviewChain chain = build_preview_chain(executor, presenter, false, epochs, admission);
  ASSERT_TRUE(chain.built);

  VideoToken token = make_token(epochs, 1);

  // scrub 事件只推进 current：token 变成软过期，但不在检查点被取消。
  epochs.advance();
  ASSERT_TRUE(token.stale());
  ASSERT_FALSE(token.cancelled());

  const VideoResult result = wait_on(executor, chain.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::ok);
  EXPECT_EQ(static_cast<CountingSourceStage*>(chain.source)->calls,
            static_cast<std::size_t>(1));
  ASSERT_EQ(presenter.ids.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(presenter.ids.front(), token.context.id);
}

TEST(Cancellation, CancelDuringFanOutCompletesJoinWithoutRendering) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  EffectChain chain = build_effect_chain(executor, epochs, admission);
  ASSERT_TRUE(chain.built);

  VideoToken token = make_token(epochs, 1);
  token.active_tracks = std::vector<TrackId>{0, 1};

  const VideoResult result = wait_on(executor, chain.flow.execute(token));

  // 轨道 0 启动后推进代次；其返回结果被框架改写为 cancelled，汇合照常完成，
  // 效果阶段不会进入排序与渲染。
  EXPECT_EQ(result.status, StageStatus::cancelled);
  EXPECT_EQ(chain.advancing->calls, static_cast<std::size_t>(1));
  EXPECT_EQ(chain.effect->render_calls, static_cast<std::size_t>(0));
}

TEST(Cancellation, SinkDropsFrameCancelledDuringUpstream) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  RecordingPresenter presenter;
  PreviewChain chain = build_preview_chain(executor, presenter, true, epochs, admission);
  ASSERT_TRUE(chain.built);

  VideoToken token = make_token(epochs, 1);

  const VideoResult result = wait_on(executor, chain.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::cancelled);
  EXPECT_EQ(static_cast<EpochAdvancingSourceStage*>(chain.source)->calls,
            static_cast<std::size_t>(1));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(Cancellation, ExportSinkDropsStaleEpochWithoutResettingQueue) {
  InlineExecutor executor;
  RecordingCommitter committer;
  ExportChain chain = build_export_chain(executor, committer);
  ASSERT_TRUE(chain.built);

  constexpr auto kInterval = std::chrono::milliseconds(33);

  VideoToken first;
  first.context.id = 0;
  first.context.epoch = 5;
  first.timeline_ts = kInterval * 0;
  EXPECT_EQ(wait_on(executor, chain.flow.execute(first)).status, StageStatus::ok);

  VideoToken second;
  second.context.id = 1;
  second.context.epoch = 5;
  second.timeline_ts = kInterval * 1;
  EXPECT_EQ(wait_on(executor, chain.flow.execute(second)).status, StageStatus::ok);
  EXPECT_EQ(chain.sink->committed(), static_cast<std::size_t>(2));

  // 旧代次迟到帧：丢弃，且不得清空新代次队列或倒退基线。
  VideoToken stale = first;
  stale.context.epoch = 4;
  const VideoResult stale_result = wait_on(executor, chain.flow.execute(stale));
  EXPECT_EQ(stale_result.status, StageStatus::cancelled);
  EXPECT_EQ(chain.sink->committed(), static_cast<std::size_t>(2));
  EXPECT_EQ(chain.sink->pending(), static_cast<std::size_t>(0));

  VideoToken third;
  third.context.id = 2;
  third.context.epoch = 5;
  third.timeline_ts = kInterval * 2;
  EXPECT_EQ(wait_on(executor, chain.flow.execute(third)).status, StageStatus::ok);

  ASSERT_EQ(chain.sink->committed(), static_cast<std::size_t>(3));
  ASSERT_EQ(committer.ids.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(committer.ids[0], TokenId{0});
  EXPECT_EQ(committer.ids[1], TokenId{1});
  EXPECT_EQ(committer.ids[2], TokenId{2});
}

TEST(Cancellation, ExportAbortDropsPendingAndRejectsLaterTokens) {
  InlineExecutor executor;
  RecordingCommitter committer;
  ExportChain chain = build_export_chain(executor, committer);
  ASSERT_TRUE(chain.built);

  VideoToken second;
  second.context.id = 1;
  second.context.epoch = 1;
  second.timeline_ts = std::chrono::milliseconds(33);
  EXPECT_EQ(wait_on(executor, chain.flow.execute(second)).status, StageStatus::ok);
  EXPECT_EQ(chain.sink->pending(), static_cast<std::size_t>(1));
  EXPECT_EQ(chain.sink->committed(), static_cast<std::size_t>(0));

  chain.sink->abort();
  EXPECT_TRUE(chain.sink->aborted());
  EXPECT_EQ(chain.sink->pending(), static_cast<std::size_t>(0));

  VideoToken first;
  first.context.id = 0;
  first.context.epoch = 1;
  EXPECT_EQ(wait_on(executor, chain.flow.execute(first)).status, StageStatus::cancelled);
  EXPECT_EQ(chain.sink->committed(), static_cast<std::size_t>(0));
  EXPECT_TRUE(committer.ids.empty());
}

TEST(Cancellation, SeekCancelsInFlightTokensAndReleasesSlots) {
  TokenAdmission admission(2);
  EpochSource epochs(4);

  VideoToken a = make_token(epochs, epochs.current());
  VideoToken b = make_token(epochs, epochs.current());
  auto slot_a = admission.try_acquire(a);
  auto slot_b = admission.try_acquire(b);
  ASSERT_TRUE(slot_a.has_value());
  ASSERT_TRUE(slot_b.has_value());

  EXPECT_FALSE(a.cancelled());
  EXPECT_FALSE(b.cancelled());

  const std::uint64_t next = epochs.seek(admission);
  EXPECT_EQ(next, std::uint64_t{5});

  EXPECT_TRUE(a.cancelled());
  EXPECT_TRUE(b.cancelled());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_EQ(admission.available(), admission.capacity());
  EXPECT_TRUE(slot_a.value().cancelled());
  EXPECT_TRUE(slot_b.value().cancelled());

  // 非终态：新代次 token 立即有效，可继续取槽位出帧。
  VideoToken c = make_token(epochs, next);
  EXPECT_FALSE(c.cancelled());
  auto slot_c = admission.try_acquire(c);
  EXPECT_TRUE(slot_c.has_value());
}

TEST(Cancellation, TokenPumpDropsOneTickDuringSeekRaceInsteadOfStopping) {
  TokenAdmission admission(2);
  EpochSource epochs(3);
  FixedIntervalClock clock(30);

  std::vector<VideoToken> tokens;
  TokenPump pump(admission, clock, [&](VideoToken token, TokenAdmission::Slot slot) {
    tokens.push_back(std::move(token));
    (void)slot;
  });

  TokenPumpConfig config;
  config.epoch = epochs.current();
  config.cancel = epochs.view();
  ASSERT_EQ(pump.start(config), static_cast<std::size_t>(1));
  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(1));
  EXPECT_FALSE(tokens.front().cancelled());

  const std::uint64_t next = epochs.seek(admission);
  EXPECT_TRUE(tokens.front().cancelled());

  // seek 与 set_epoch 之间的竞态：这一拍只丢帧，不终止会话。
  EXPECT_FALSE(pump.pump());
  EXPECT_TRUE(pump.running());
  EXPECT_EQ(pump.dropped(), static_cast<std::size_t>(1));

  pump.set_epoch(next);
  EXPECT_TRUE(pump.pump());
  ASSERT_EQ(tokens.size(), static_cast<std::size_t>(2));
  EXPECT_FALSE(tokens.back().cancelled());
}

TEST(Cancellation, ExportResumeContinuesFromCheckpoint) {
  InlineExecutor executor;
  RecordingCommitter committer;
  ExportChain first = build_export_chain(executor, committer);
  ASSERT_TRUE(first.built);

  constexpr auto kInterval = std::chrono::milliseconds(33);

  VideoToken t0;
  t0.context.id = 0;
  t0.context.epoch = 1;
  t0.timeline_ts = kInterval * 0;
  EXPECT_EQ(wait_on(executor, first.flow.execute(t0)).status, StageStatus::ok);

  VideoToken t1;
  t1.context.id = 1;
  t1.context.epoch = 1;
  t1.timeline_ts = kInterval * 1;
  EXPECT_EQ(wait_on(executor, first.flow.execute(t1)).status, StageStatus::ok);
  ASSERT_EQ(first.sink->committed(), static_cast<std::size_t>(2));

  first.sink->abort();
  ASSERT_TRUE(first.sink->aborted());
  const TokenId resume_id = first.sink->next_token_id();
  const auto resume_ts = first.sink->last_committed_ts();
  EXPECT_EQ(resume_id, TokenId{2});
  EXPECT_EQ(resume_ts, kInterval);

  ExportChain resumed = build_export_chain(executor, committer, resume_id, resume_ts, true);
  ASSERT_TRUE(resumed.built);

  // 跨运行时间戳必须严格递增：等于检查点时间戳会被拒绝。
  VideoToken equal_ts;
  equal_ts.context.id = 2;
  equal_ts.context.epoch = 1;
  equal_ts.timeline_ts = kInterval;
  EXPECT_EQ(wait_on(executor, resumed.flow.execute(equal_ts)).status, StageStatus::failed);

  VideoToken t2;
  t2.context.id = 2;
  t2.context.epoch = 1;
  t2.timeline_ts = kInterval * 2;
  EXPECT_EQ(wait_on(executor, resumed.flow.execute(t2)).status, StageStatus::ok);

  ASSERT_EQ(committer.ids.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(committer.ids[2], TokenId{2});
  EXPECT_EQ(resumed.sink->next_token_id(), TokenId{3});
  EXPECT_EQ(resumed.sink->last_committed_ts(), kInterval * 2);
}
