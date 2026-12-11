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
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/export_sink.hpp"
#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/preview_sink.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/core/runtime/run_on.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::ClipDecodeOp;
using mediaflow::core::CompositorOp;
using mediaflow::core::EpochSource;
using mediaflow::core::EvaluatedInput;
using mediaflow::core::Executor;
using mediaflow::core::ExportSink;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFrameCommitter;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::IRenderNodeEvaluator;
using mediaflow::core::NodeOutputs;
using mediaflow::core::PortRef;
using mediaflow::core::PreviewSink;
using mediaflow::core::RenderNode;
using mediaflow::core::RenderPlan;
using mediaflow::core::run_on;
using mediaflow::core::ExecStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::TokenAdmission;
using mediaflow::core::TokenId;
using mediaflow::core::TokenPump;
using mediaflow::core::TokenPumpConfig;
using mediaflow::core::TrackId;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoToken;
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

struct PreviewPipeline {
  PreviewPipeline(InlineExecutor& exec, RecordingPresenter& presenter, bool do_advance_epoch,
                  EpochSource& epoch_src, TokenAdmission& adm)
      : executor(exec),
        sink("preview", exec, presenter),
        advance_epoch(do_advance_epoch),
        epochs(epoch_src),
        admission(adm) {}

  Task<VideoResult> execute(const VideoToken& token) {
    VideoResult upstream = co_await run_on<VideoResult>(
        executor, token, "source", nullptr, [this]() -> Task<VideoResult> {
          ++source_calls;
          if (advance_epoch) {
            epochs.seek(admission);
          }
          co_return VideoResult::success(make_frame(advance_epoch ? 2 : 1));
        });
    co_return co_await sink.consume(token, std::move(upstream));
  }

  InlineExecutor& executor;
  PreviewSink sink;
  bool advance_epoch = false;
  EpochSource& epochs;
  TokenAdmission& admission;
  std::size_t source_calls = 0;
};

// 在第一个 decode 节点执行期间触发硬 seek，验证 FrameGraphExecutor 汇合后不进入合成。
class CancellingEvaluator final : public IRenderNodeEvaluator {
 public:
  CancellingEvaluator(InlineExecutor& executor, EpochSource& epochs, TokenAdmission& admission)
      : executor_(executor), epochs_(epochs), admission_(admission) {}

  std::size_t advancing_calls = 0;
  std::size_t compositor_calls = 0;

  Executor& executor_for(const RenderNode&) noexcept override { return executor_; }

  Task<NodeOutputs> evaluate(const RenderNode& node, const std::vector<EvaluatedInput>&,
                             const VideoToken&) override {
    if (const auto* decode = std::get_if<ClipDecodeOp>(&node.op)) {
      if (decode->track_id == 0) {
        ++advancing_calls;
        epochs_.seek(admission_);
        co_return NodeOutputs::single(make_frame(2));
      }
      co_return NodeOutputs::single(make_frame(1));
    }
    ++compositor_calls;
    co_return NodeOutputs::single(make_frame(99));
  }

 private:
  InlineExecutor& executor_;
  EpochSource& epochs_;
  TokenAdmission& admission_;
};

struct ExportPipeline {
  ExportPipeline(InlineExecutor& exec, RecordingCommitter& committer,
                 TokenId first_token_id = 0, std::chrono::nanoseconds last_committed_ts = {},
                 bool has_committed = false)
      : executor(exec),
        sink("export", exec, committer, first_token_id, last_committed_ts, has_committed) {}

  Task<VideoResult> execute(const VideoToken& token) {
    VideoResult upstream = co_await run_on<VideoResult>(
        executor, token, "source", nullptr,
        []() -> Task<VideoResult> { co_return VideoResult::success(make_frame(1)); });
    co_return co_await sink.consume(token, std::move(upstream));
  }

  InlineExecutor& executor;
  ExportSink sink;
};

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
  PreviewPipeline pipeline(executor, presenter, false, epochs, admission);

  VideoToken token = make_token(epochs, 0);  // 已落后于当前代次 1

  const VideoResult result = wait_on(executor, pipeline.execute(token));

  EXPECT_EQ(result.status, ExecStatus::cancelled);
  EXPECT_EQ(pipeline.source_calls, static_cast<std::size_t>(0));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(Cancellation, SoftStaleTokenStillRunsAndPresents) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  RecordingPresenter presenter;
  PreviewPipeline pipeline(executor, presenter, false, epochs, admission);

  VideoToken token = make_token(epochs, 1);

  // scrub 事件只推进 current：token 变成软过期，但不在检查点被取消。
  epochs.advance();
  ASSERT_TRUE(token.stale());
  ASSERT_FALSE(token.cancelled());

  const VideoResult result = wait_on(executor, pipeline.execute(token));

  EXPECT_EQ(result.status, ExecStatus::ok);
  EXPECT_EQ(pipeline.source_calls, static_cast<std::size_t>(1));
  ASSERT_EQ(presenter.ids.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(presenter.ids.front(), token.context.id);
}

TEST(Cancellation, CancelDuringFanOutCompletesJoinWithoutRendering) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  CancellingEvaluator evaluator(executor, epochs, admission);

  RenderPlan plan;
  RenderNode n0;
  n0.id = 0;
  ClipDecodeOp d0;
  d0.track_id = 0;
  d0.clip_id = 1;
  n0.op = d0;

  RenderNode n1;
  n1.id = 1;
  ClipDecodeOp d1;
  d1.track_id = 1;
  d1.clip_id = 2;
  n1.op = d1;

  RenderNode comp;
  comp.id = 2;
  comp.inputs = {PortRef{0, 0}, PortRef{1, 0}};
  comp.op = CompositorOp{};

  plan.nodes = {n0, n1, comp};
  plan.root = 2;

  VideoToken token = make_token(epochs, 1);
  const VideoResult result =
      wait_on(executor, mediaflow::core::execute_render_plan(plan, token, evaluator, executor));

  // 轨道 0 启动后推进代次；其返回结果被 run_on 改写为 cancelled，图求值不会进入合成节点。
  EXPECT_EQ(result.status, ExecStatus::cancelled);
  EXPECT_EQ(evaluator.advancing_calls, static_cast<std::size_t>(1));
  EXPECT_EQ(evaluator.compositor_calls, static_cast<std::size_t>(0));
}

TEST(Cancellation, SinkDropsFrameCancelledDuringUpstream) {
  InlineExecutor executor;
  EpochSource epochs(1);
  TokenAdmission admission(4);
  RecordingPresenter presenter;
  PreviewPipeline pipeline(executor, presenter, true, epochs, admission);

  VideoToken token = make_token(epochs, 1);

  const VideoResult result = wait_on(executor, pipeline.execute(token));

  EXPECT_EQ(result.status, ExecStatus::cancelled);
  EXPECT_EQ(pipeline.source_calls, static_cast<std::size_t>(1));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(Cancellation, ExportSinkDropsStaleEpochWithoutResettingQueue) {
  InlineExecutor executor;
  RecordingCommitter committer;
  ExportPipeline pipeline(executor, committer);

  constexpr auto kInterval = std::chrono::milliseconds(33);

  VideoToken first;
  first.context.id = 0;
  first.context.epoch = 5;
  first.timeline_ts = kInterval * 0;
  EXPECT_EQ(wait_on(executor, pipeline.execute(first)).status, ExecStatus::ok);

  VideoToken second;
  second.context.id = 1;
  second.context.epoch = 5;
  second.timeline_ts = kInterval * 1;
  EXPECT_EQ(wait_on(executor, pipeline.execute(second)).status, ExecStatus::ok);
  EXPECT_EQ(pipeline.sink.committed(), static_cast<std::size_t>(2));

  // 旧代次迟到帧：丢弃，且不得清空新代次队列或倒退基线。
  VideoToken stale = first;
  stale.context.epoch = 4;
  const VideoResult stale_result = wait_on(executor, pipeline.execute(stale));
  EXPECT_EQ(stale_result.status, ExecStatus::cancelled);
  EXPECT_EQ(pipeline.sink.committed(), static_cast<std::size_t>(2));
  EXPECT_EQ(pipeline.sink.pending(), static_cast<std::size_t>(0));

  VideoToken third;
  third.context.id = 2;
  third.context.epoch = 5;
  third.timeline_ts = kInterval * 2;
  EXPECT_EQ(wait_on(executor, pipeline.execute(third)).status, ExecStatus::ok);

  ASSERT_EQ(pipeline.sink.committed(), static_cast<std::size_t>(3));
  ASSERT_EQ(committer.ids.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(committer.ids[0], TokenId{0});
  EXPECT_EQ(committer.ids[1], TokenId{1});
  EXPECT_EQ(committer.ids[2], TokenId{2});
}

TEST(Cancellation, ExportAbortDropsPendingAndRejectsLaterTokens) {
  InlineExecutor executor;
  RecordingCommitter committer;
  ExportPipeline pipeline(executor, committer);

  VideoToken second;
  second.context.id = 1;
  second.context.epoch = 1;
  second.timeline_ts = std::chrono::milliseconds(33);
  EXPECT_EQ(wait_on(executor, pipeline.execute(second)).status, ExecStatus::ok);
  EXPECT_EQ(pipeline.sink.pending(), static_cast<std::size_t>(1));
  EXPECT_EQ(pipeline.sink.committed(), static_cast<std::size_t>(0));

  pipeline.sink.abort();
  EXPECT_TRUE(pipeline.sink.aborted());
  EXPECT_EQ(pipeline.sink.pending(), static_cast<std::size_t>(0));

  VideoToken first;
  first.context.id = 0;
  first.context.epoch = 1;
  EXPECT_EQ(wait_on(executor, pipeline.execute(first)).status, ExecStatus::cancelled);
  EXPECT_EQ(pipeline.sink.committed(), static_cast<std::size_t>(0));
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
  ExportPipeline first(executor, committer);

  constexpr auto kInterval = std::chrono::milliseconds(33);

  VideoToken t0;
  t0.context.id = 0;
  t0.context.epoch = 1;
  t0.timeline_ts = kInterval * 0;
  EXPECT_EQ(wait_on(executor, first.execute(t0)).status, ExecStatus::ok);

  VideoToken t1;
  t1.context.id = 1;
  t1.context.epoch = 1;
  t1.timeline_ts = kInterval * 1;
  EXPECT_EQ(wait_on(executor, first.execute(t1)).status, ExecStatus::ok);
  ASSERT_EQ(first.sink.committed(), static_cast<std::size_t>(2));

  first.sink.abort();
  ASSERT_TRUE(first.sink.aborted());
  const TokenId resume_id = first.sink.next_token_id();
  const auto resume_ts = first.sink.last_committed_ts();
  EXPECT_EQ(resume_id, TokenId{2});
  EXPECT_EQ(resume_ts, kInterval);

  ExportPipeline resumed(executor, committer, resume_id, resume_ts, true);

  // 跨运行时间戳必须严格递增：等于检查点时间戳会被拒绝。
  VideoToken equal_ts;
  equal_ts.context.id = 2;
  equal_ts.context.epoch = 1;
  equal_ts.timeline_ts = kInterval;
  EXPECT_EQ(wait_on(executor, resumed.execute(equal_ts)).status, ExecStatus::failed);

  VideoToken t2;
  t2.context.id = 2;
  t2.context.epoch = 1;
  t2.timeline_ts = kInterval * 2;
  EXPECT_EQ(wait_on(executor, resumed.execute(t2)).status, ExecStatus::ok);

  ASSERT_EQ(committer.ids.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(committer.ids[2], TokenId{2});
  EXPECT_EQ(resumed.sink.next_token_id(), TokenId{3});
  EXPECT_EQ(resumed.sink.last_committed_ts(), kInterval * 2);
}
