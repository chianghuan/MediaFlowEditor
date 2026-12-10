// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/export_sink_stage.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::ExportSinkStage;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFrameCommitter;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::OutputKind;
using mediaflow::core::PreviewSinkStage;
using mediaflow::core::SerialExecutor;
using mediaflow::core::StageError;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::TokenId;
using mediaflow::core::VideoFlow;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::VideoToken;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoStage;
using mediaflow::test::wait_on;

using TimePoint = std::chrono::steady_clock::time_point;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 32);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

int frame_value(const FrameRef& frame) { return *frame.as<int>(); }

class CountingSourceStage final : public VideoStage {
 public:
  CountingSourceStage(std::string_view name, mediaflow::core::Executor& executor, int value,
                      TimePoint* now, bool advance_during_render)
      : VideoStage(name, executor),
        value_(value),
        now_(now),
        advance_during_render_(advance_during_render) {}

  std::size_t calls = 0;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    ++calls;
    if (advance_during_render_ && now_ != nullptr) {
      *now_ = token.context.deadline + std::chrono::milliseconds(1);
    }
    co_return VideoResult::success(make_frame(value_));
  }

 private:
  int value_;
  TimePoint* now_;
  bool advance_during_render_;
};

class RecordingPresenter final : public IFramePresenter {
 public:
  bool fail = false;
  std::vector<TokenId> ids;
  std::vector<std::chrono::nanoseconds> timestamps;

  Status present(const VideoToken& token, const FrameRef&) override {
    if (fail) {
      return mediaflow::core::ErrorCode::render_failed;
    }
    ids.push_back(token.context.id);
    timestamps.push_back(token.timeline_ts);
    return {};
  }
};

class TokenGate {
 public:
  void enter(TokenId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    entered_.insert(id);
    cv_.notify_all();
  }

  void release(TokenId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    released_.insert(id);
    cv_.notify_all();
  }

  void finish(TokenId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_.insert(id);
    cv_.notify_all();
  }

  bool wait_entered(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [&] { return entered_.size() >= count; });
  }

  bool wait_released(TokenId id) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [&] { return released_.count(id) != 0; });
  }

  bool wait_finished(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [&] { return finished_.size() >= count; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::set<TokenId> entered_;
  std::set<TokenId> released_;
  std::set<TokenId> finished_;
};

// 强制每次 schedule_on 都投递到线程池，避免 is_current() 快速路径把阻塞的
// 门闩阶段内联到 drain 线程上，从而让多个 token 真正并行等待。
class PostOnlyExecutor final : public mediaflow::core::Executor {
 public:
  explicit PostOnlyExecutor(mediaflow::core::Executor& base) : base_(base) {}

  void post(std::coroutine_handle<> handle) override { base_.post(handle); }
  bool is_current() const override { return false; }

 private:
  mediaflow::core::Executor& base_;
};

struct ThreadJoinOnExit {
  std::vector<std::thread>& threads;

  ~ThreadJoinOnExit() {
    for (std::thread& thread : threads) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }
};

struct GateReleaseOnExit {
  TokenGate& gate;

  ~GateReleaseOnExit() {
    gate.release(0);
    gate.release(1);
    gate.release(2);
  }
};

class GatedSourceStage final : public VideoStage {
 public:
  GatedSourceStage(std::string_view name, mediaflow::core::Executor& executor, TokenGate& gate)
      : VideoStage(name, executor), gate_(gate) {}

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    gate_.enter(token.context.id);
    if (!gate_.wait_released(token.context.id)) {
      co_return VideoResult::failed(StageError::execution_failed);
    }
    gate_.finish(token.context.id);
    co_return VideoResult::success(make_frame(static_cast<int>(token.context.id)));
  }

 private:
  TokenGate& gate_;
};

class RecordingCommitter final : public IFrameCommitter {
 public:
  Status commit(const VideoToken& token, const FrameRef& frame) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ids_.push_back(token.context.id);
    timestamps_.push_back(token.timeline_ts);
    values_.push_back(frame_value(frame));
    return {};
  }

  std::size_t count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ids_.size();
  }

  std::vector<TokenId> ids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ids_;
  }

  std::vector<std::chrono::nanoseconds> timestamps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timestamps_;
  }

  std::vector<int> values() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return values_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<TokenId> ids_;
  std::vector<std::chrono::nanoseconds> timestamps_;
  std::vector<int> values_;
};

struct PreviewGraph {
  VideoFlow flow;
  CountingSourceStage* source = nullptr;
  bool built = false;
};

PreviewGraph build_preview_graph(InlineExecutor& executor, RecordingPresenter& presenter,
                                 TimePoint& now, bool advance_during_render) {
  VideoFlowBuilder builder;
  auto& source =
      builder.add_stage<CountingSourceStage>("source", executor, 42, &now, advance_during_render);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", executor, presenter,
                                                   [&now] { return now; });
  const bool wired = builder.connect(source, sink) == FlowError::none &&
                     builder.set_output(sink) == FlowError::none;

  auto built = builder.build();

  PreviewGraph graph;
  graph.built = wired && built.ok();
  if (graph.built) {
    graph.flow = std::move(built.flow);
    graph.source = &source;
  }
  return graph;
}

}  // namespace

TEST(PreviewSink, PresentsEveryFrameWithinDeadline) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewGraph graph = build_preview_graph(executor, presenter, now, false);
  ASSERT_TRUE(graph.built);

  constexpr auto kInterval = std::chrono::milliseconds(33);
  for (int i = 0; i < 6; ++i) {
    VideoToken token;
    token.context.id = static_cast<TokenId>(i);
    token.timeline_ts = kInterval * i;
    now = TimePoint(kInterval * i);
    token.context.deadline = now + kInterval;
    now += std::chrono::milliseconds(10);

    const VideoResult result = wait_on(executor, graph.flow.execute(token));
    EXPECT_EQ(result.status, StageStatus::ok);
  }

  EXPECT_EQ(graph.source->calls, static_cast<std::size_t>(6));
  ASSERT_EQ(presenter.ids.size(), static_cast<std::size_t>(6));
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(presenter.ids[static_cast<std::size_t>(i)], static_cast<TokenId>(i));
    EXPECT_EQ(presenter.timestamps[static_cast<std::size_t>(i)], kInterval * i);
  }
}

TEST(PreviewSink, LateTokenSkipsPresentationWithoutPullingUpstream) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewGraph graph = build_preview_graph(executor, presenter, now, false);
  ASSERT_TRUE(graph.built);

  now = TimePoint(std::chrono::seconds(1));
  VideoToken token;
  token.context.id = 7;
  token.context.deadline = now - std::chrono::milliseconds(1);

  const VideoResult result = wait_on(executor, graph.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::skipped);
  EXPECT_EQ(graph.source->calls, static_cast<std::size_t>(0));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(PreviewSink, TokenThatExpiresDuringUpstreamWaitIsSkipped) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewGraph graph = build_preview_graph(executor, presenter, now, true);
  ASSERT_TRUE(graph.built);

  now = TimePoint(std::chrono::seconds(1));
  VideoToken token;
  token.context.id = 8;
  token.timeline_ts = std::chrono::milliseconds(500);
  token.context.deadline = now + std::chrono::milliseconds(33);

  const VideoResult result = wait_on(executor, graph.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::skipped);
  EXPECT_EQ(graph.source->calls, static_cast<std::size_t>(1));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(PreviewSink, PresentFailureSurfacesAsStageFailure) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  presenter.fail = true;
  TimePoint now{};
  PreviewGraph graph = build_preview_graph(executor, presenter, now, false);
  ASSERT_TRUE(graph.built);

  VideoToken token;
  token.context.id = 9;

  const VideoResult result = wait_on(executor, graph.flow.execute(token));

  EXPECT_EQ(result.status, StageStatus::failed);
  EXPECT_EQ(result.error, StageError::execution_failed);
  EXPECT_EQ(graph.source->calls, static_cast<std::size_t>(1));
}

TEST(ExportSink, CommitsOutOfOrderCompletionsInTimestampOrder) {
  ThreadPoolExecutor pool(6);
  SerialExecutor sink_strand(pool);
  PostOnlyExecutor source_exec(pool);
  TokenGate gate;
  RecordingCommitter committer;

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<GatedSourceStage>("source", source_exec, gate);
  auto& sink = builder.add_stage<ExportSinkStage>("export", sink_strand, committer);
  ASSERT_EQ(builder.connect(source, sink), FlowError::none);
  ASSERT_EQ(builder.set_output(sink), FlowError::none);

  auto built = builder.build();
  ASSERT_TRUE(built.ok());
  VideoFlow flow = std::move(built.flow);

  constexpr auto kInterval = std::chrono::milliseconds(33);
  std::array<StageStatus, 3> statuses{};
  std::vector<std::thread> workers;

  for (int i = 0; i < 3; ++i) {
    VideoToken token;
    token.context.id = static_cast<TokenId>(i);
    token.context.epoch = 3;
    token.timeline_ts = kInterval * i;
    token.context.output_kind = OutputKind::export_;
    workers.emplace_back([&, token, i] {
      statuses[static_cast<std::size_t>(i)] = wait_on(sink_strand, flow.execute(token)).status;
    });
  }

  ThreadJoinOnExit join_guard{workers};
  GateReleaseOnExit release_guard{gate};

  ASSERT_TRUE(gate.wait_entered(3));

  // 1、2 先完成，但 0 未到，提交必须阻塞。
  gate.release(1);
  ASSERT_TRUE(gate.wait_finished(1));
  EXPECT_EQ(committer.count(), static_cast<std::size_t>(0));

  gate.release(2);
  ASSERT_TRUE(gate.wait_finished(2));
  EXPECT_EQ(committer.count(), static_cast<std::size_t>(0));

  gate.release(0);
  for (std::thread& worker : workers) {
    worker.join();
  }

  for (StageStatus status : statuses) {
    EXPECT_EQ(status, StageStatus::ok);
  }

  const std::vector<TokenId> ids = committer.ids();
  ASSERT_EQ(ids.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(ids[0], static_cast<TokenId>(0));
  EXPECT_EQ(ids[1], static_cast<TokenId>(1));
  EXPECT_EQ(ids[2], static_cast<TokenId>(2));

  const std::vector<std::chrono::nanoseconds> timestamps = committer.timestamps();
  ASSERT_EQ(timestamps.size(), static_cast<std::size_t>(3));
  EXPECT_TRUE(timestamps[0] < timestamps[1]);
  EXPECT_TRUE(timestamps[1] < timestamps[2]);

  const std::vector<int> values = committer.values();
  ASSERT_EQ(values.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(values[0], 0);
  EXPECT_EQ(values[1], 1);
  EXPECT_EQ(values[2], 2);
}

namespace {

// 每次读取推进 5ms：让「入口 → 呈现返回」的差值可精确断言。
struct StepClock {
  TimePoint base{};
  std::chrono::milliseconds step{5};
  int calls = 0;

  TimePoint operator()() { return base + step * calls++; }
};

struct PreviewLatencyGraph {
  VideoFlow flow;
  PreviewSinkStage* sink = nullptr;
  bool built = false;
};

PreviewLatencyGraph build_latency_graph(InlineExecutor& executor, RecordingPresenter& presenter,
                                        StepClock& clock) {
  VideoFlowBuilder builder;
  auto& source = builder.add_stage<CountingSourceStage>("source", executor, 7, nullptr, false);
  auto& sink = builder.add_stage<PreviewSinkStage>("preview", executor, presenter,
                                                   [&clock] { return clock(); });
  const bool wired = builder.connect(source, sink) == FlowError::none &&
                     builder.set_output(sink) == FlowError::none;
  auto built = builder.build();

  PreviewLatencyGraph graph;
  graph.built = wired && built.ok();
  if (graph.built) {
    graph.flow = std::move(built.flow);
    graph.sink = &sink;
  }
  return graph;
}

}  // namespace

TEST(PreviewSink, ReportsPresentLatencyForSyncQuery) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  StepClock clock;
  PreviewLatencyGraph graph = build_latency_graph(executor, presenter, clock);
  ASSERT_TRUE(graph.built);
  ASSERT_TRUE(graph.sink != nullptr);

  VideoToken token;
  token.context.id = 1;
  token.timeline_ts = std::chrono::milliseconds(10);

  const VideoResult result = wait_on(executor, graph.flow.execute(token));
  EXPECT_EQ(result.status, StageStatus::ok);
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(1));
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::milliseconds(5));

  // 可重复查询，且不推进或改写已上报值。
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::milliseconds(5));
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(1));
}

TEST(PreviewSink, DoesNotReportLatencyForSkippedCancelledOrFailedTokens) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  StepClock clock;
  PreviewLatencyGraph graph = build_latency_graph(executor, presenter, clock);
  ASSERT_TRUE(graph.built);
  ASSERT_TRUE(graph.sink != nullptr);
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::nanoseconds::zero());

  // 迟到：入口即跳过，不呈现。
  VideoToken late_token;
  late_token.context.id = 2;
  late_token.context.deadline = clock.base - std::chrono::milliseconds(1);
  EXPECT_EQ(wait_on(executor, graph.flow.execute(late_token)).status, StageStatus::skipped);
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::nanoseconds::zero());

  // 取消：代次低于硬取消下限。
  std::atomic<std::uint64_t> current{2};
  std::atomic<std::uint64_t> floor{2};
  VideoToken cancelled_token;
  cancelled_token.context.id = 3;
  cancelled_token.context.epoch = 1;
  cancelled_token.context.cancel = mediaflow::core::CancelView(&current, &floor);
  EXPECT_EQ(wait_on(executor, graph.flow.execute(cancelled_token)).status,
            StageStatus::cancelled);
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::nanoseconds::zero());

  // 呈现失败：不更新延迟。
  presenter.fail = true;
  VideoToken failing_token;
  failing_token.context.id = 4;
  EXPECT_EQ(wait_on(executor, graph.flow.execute(failing_token)).status, StageStatus::failed);
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::nanoseconds::zero());

  // 随后的成功呈现正常上报。
  presenter.fail = false;
  VideoToken ok_token;
  ok_token.context.id = 5;
  EXPECT_EQ(wait_on(executor, graph.flow.execute(ok_token)).status, StageStatus::ok);
  EXPECT_EQ(graph.sink->presented(), static_cast<std::size_t>(1));
  EXPECT_EQ(graph.sink->present_latency(), std::chrono::milliseconds(5));
}
