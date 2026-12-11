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
#include "mediaflow/core/runtime/export_sink.hpp"
#include "mediaflow/core/runtime/preview_sink.hpp"
#include "mediaflow/core/runtime/run_on.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::ExportSink;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFrameCommitter;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::OutputKind;
using mediaflow::core::PreviewSink;
using mediaflow::core::SerialExecutor;
using mediaflow::core::ExecError;
using mediaflow::core::ExecStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::TokenId;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoToken;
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
// 门闩任务内联到 drain 线程上，从而让多个 token 真正并行等待。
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

Task<VideoResult> gated_produce_and_consume(mediaflow::core::Executor& source_exec, TokenGate& gate,
                                            ExportSink& sink, VideoToken token) {
  VideoResult produced = co_await mediaflow::core::run_on<VideoResult>(
      source_exec, token, "source", nullptr, [&gate, &token]() -> Task<VideoResult> {
        gate.enter(token.context.id);
        if (!gate.wait_released(token.context.id)) {
          co_return VideoResult::failed(ExecError::execution_failed);
        }
        gate.finish(token.context.id);
        co_return VideoResult::success(make_frame(static_cast<int>(token.context.id)));
      });
  co_return co_await sink.consume(token, std::move(produced));
}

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

// 每次读取推进 5ms：让「入口 → 呈现返回」的差值可精确断言。
struct StepClock {
  TimePoint base{};
  std::chrono::milliseconds step{5};
  int calls = 0;

  TimePoint operator()() { return base + step * calls++; }
};

}  // namespace

TEST(PreviewSink, PresentsEveryFrameWithinDeadline) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewSink sink("preview", executor, presenter, [&now] { return now; });

  constexpr auto kInterval = std::chrono::milliseconds(33);
  for (int i = 0; i < 6; ++i) {
    VideoToken token;
    token.context.id = static_cast<TokenId>(i);
    token.timeline_ts = kInterval * i;
    now = TimePoint(kInterval * i);
    token.context.deadline = now + kInterval;
    now += std::chrono::milliseconds(10);

    const VideoResult result = wait_on(executor, sink.consume(token, VideoResult::success(make_frame(42))));
    EXPECT_EQ(result.status, ExecStatus::ok);
  }

  ASSERT_EQ(presenter.ids.size(), static_cast<std::size_t>(6));
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(presenter.ids[static_cast<std::size_t>(i)], static_cast<TokenId>(i));
    EXPECT_EQ(presenter.timestamps[static_cast<std::size_t>(i)], kInterval * i);
  }
}

TEST(PreviewSink, LateTokenSkipsPresentation) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewSink sink("preview", executor, presenter, [&now] { return now; });

  now = TimePoint(std::chrono::seconds(1));
  VideoToken token;
  token.context.id = 7;
  token.context.deadline = now - std::chrono::milliseconds(1);

  const VideoResult result = wait_on(executor, sink.consume(token, VideoResult::success(make_frame(42))));

  EXPECT_EQ(result.status, ExecStatus::skipped);
  EXPECT_EQ(sink.skipped(), static_cast<std::size_t>(1));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(PreviewSink, TokenThatExpiresBeforeConsumeIsSkipped) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  TimePoint now{};
  PreviewSink sink("preview", executor, presenter, [&now] { return now; });

  now = TimePoint(std::chrono::seconds(1));
  VideoToken token;
  token.context.id = 8;
  token.timeline_ts = std::chrono::milliseconds(500);
  token.context.deadline = now + std::chrono::milliseconds(33);

  // 模拟上游耗时超过截止时间后把帧送入汇点。
  now = token.context.deadline + std::chrono::milliseconds(1);
  const VideoResult result = wait_on(executor, sink.consume(token, VideoResult::success(make_frame(42))));

  EXPECT_EQ(result.status, ExecStatus::skipped);
  EXPECT_EQ(sink.skipped(), static_cast<std::size_t>(1));
  EXPECT_TRUE(presenter.ids.empty());
}

TEST(PreviewSink, PresentFailureSurfacesAsStageFailure) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  presenter.fail = true;
  TimePoint now{};
  PreviewSink sink("preview", executor, presenter, [&now] { return now; });

  VideoToken token;
  token.context.id = 9;

  const VideoResult result = wait_on(executor, sink.consume(token, VideoResult::success(make_frame(42))));

  EXPECT_EQ(result.status, ExecStatus::failed);
  EXPECT_EQ(result.error, ExecError::execution_failed);
}

TEST(ExportSink, CommitsOutOfOrderCompletionsInTimestampOrder) {
  ThreadPoolExecutor pool(6);
  SerialExecutor sink_strand(pool);
  PostOnlyExecutor source_exec(pool);
  TokenGate gate;
  RecordingCommitter committer;
  ExportSink sink("export", sink_strand, committer);

  constexpr auto kInterval = std::chrono::milliseconds(33);
  std::array<ExecStatus, 3> statuses{};
  std::vector<std::thread> workers;

  for (int i = 0; i < 3; ++i) {
    VideoToken token;
    token.context.id = static_cast<TokenId>(i);
    token.context.epoch = 3;
    token.timeline_ts = kInterval * i;
    token.context.output_kind = OutputKind::export_;
    workers.emplace_back([&, token, i] {
      statuses[static_cast<std::size_t>(i)] =
          wait_on(sink_strand, gated_produce_and_consume(source_exec, gate, sink, token)).status;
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

  for (ExecStatus status : statuses) {
    EXPECT_EQ(status, ExecStatus::ok);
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

TEST(PreviewSink, ReportsPresentLatencyForSyncQuery) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  StepClock clock;
  PreviewSink sink("preview", executor, presenter, [&clock] { return clock(); });

  VideoToken token;
  token.context.id = 1;
  token.timeline_ts = std::chrono::milliseconds(10);

  const VideoResult result = wait_on(executor, sink.consume(token, VideoResult::success(make_frame(7))));
  EXPECT_EQ(result.status, ExecStatus::ok);
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(1));
  EXPECT_EQ(sink.present_latency(), std::chrono::milliseconds(5));

  // 可重复查询，且不推进或改写已上报值。
  EXPECT_EQ(sink.present_latency(), std::chrono::milliseconds(5));
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(1));
}

TEST(PreviewSink, DoesNotReportLatencyForSkippedCancelledOrFailedTokens) {
  InlineExecutor executor;
  RecordingPresenter presenter;
  StepClock clock;
  PreviewSink sink("preview", executor, presenter, [&clock] { return clock(); });
  EXPECT_EQ(sink.present_latency(), std::chrono::nanoseconds::zero());

  // 迟到：入口即跳过，不呈现。
  VideoToken late_token;
  late_token.context.id = 2;
  late_token.context.deadline = clock.base - std::chrono::milliseconds(1);
  EXPECT_EQ(wait_on(executor, sink.consume(late_token, VideoResult::success(make_frame(7)))).status,
            ExecStatus::skipped);
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(sink.present_latency(), std::chrono::nanoseconds::zero());

  // 取消：代次低于硬取消下限。
  std::atomic<std::uint64_t> current{2};
  std::atomic<std::uint64_t> floor{2};
  VideoToken cancelled_token;
  cancelled_token.context.id = 3;
  cancelled_token.context.epoch = 1;
  cancelled_token.context.cancel = mediaflow::core::CancelView(&current, &floor);
  EXPECT_EQ(
      wait_on(executor, sink.consume(cancelled_token, VideoResult::success(make_frame(7)))).status,
      ExecStatus::cancelled);
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(sink.present_latency(), std::chrono::nanoseconds::zero());

  // 呈现失败：不更新延迟。
  presenter.fail = true;
  VideoToken failing_token;
  failing_token.context.id = 4;
  EXPECT_EQ(
      wait_on(executor, sink.consume(failing_token, VideoResult::success(make_frame(7)))).status,
      ExecStatus::failed);
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(0));
  EXPECT_EQ(sink.present_latency(), std::chrono::nanoseconds::zero());

  // 随后的成功呈现正常上报。
  presenter.fail = false;
  VideoToken ok_token;
  ok_token.context.id = 5;
  EXPECT_EQ(wait_on(executor, sink.consume(ok_token, VideoResult::success(make_frame(7)))).status,
            ExecStatus::ok);
  EXPECT_EQ(sink.presented(), static_cast<std::size_t>(1));
  EXPECT_EQ(sink.present_latency(), std::chrono::milliseconds(5));
}
