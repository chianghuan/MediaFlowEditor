// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/preview_sink.hpp"
#include "mediaflow/core/runtime/run_on.hpp"
#include "mediaflow/core/runtime/video_result.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace std::chrono_literals;

using mediaflow::core::byte_buffer_traits;
using mediaflow::core::Executor;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::Metrics;
using mediaflow::core::MetricsSink;
using mediaflow::core::PhaseSample;
using mediaflow::core::PhaseTimer;
using mediaflow::core::PreviewSink;
using mediaflow::core::run_on;
using mediaflow::core::ExecStatus;
using mediaflow::core::Status;
using mediaflow::core::sync_wait;
using mediaflow::core::Task;
using mediaflow::core::TokenId;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoToken;
using mediaflow::core::WaitPhase;

// 手动时钟：测试注入的耗时完全确定，不依赖真实睡眠。
struct ManualClock {
  static inline std::chrono::nanoseconds value{0};

  static Metrics::Clock::time_point now() noexcept { return Metrics::Clock::time_point{value}; }
  static void reset() noexcept { value = std::chrono::nanoseconds::zero(); }
  static void advance(std::chrono::nanoseconds delta) noexcept { value += delta; }
};

class RecordingSink final : public MetricsSink {
 public:
  void on_phase(const PhaseSample& sample) override { samples_.push_back(sample); }

  const std::vector<PhaseSample>& samples() const noexcept { return samples_; }
  void clear() noexcept { samples_.clear(); }

 private:
  std::vector<PhaseSample> samples_;
};

class ClockAdvancingPresenter final : public IFramePresenter {
 public:
  explicit ClockAdvancingPresenter(std::chrono::nanoseconds cost) : cost_(cost) {}

  Status present(const VideoToken&, const FrameRef&) override {
    ManualClock::advance(cost_);
    return {};
  }

 private:
  std::chrono::nanoseconds cost_;
};

// source -> slow -> tap 三步 run_on 链，用于验证 wall 与 upstream 归因。
struct RunOnChain {
  RunOnChain(InlineExecutor& executor, std::chrono::nanoseconds slow_delay,
             std::vector<TokenId>* seen)
      : executor_(executor), slow_delay_(slow_delay), seen_(seen) {}

  void set_metrics(Metrics* metrics) noexcept { metrics_ = metrics; }

  Task<VideoResult> execute(const VideoToken& token) { return run_tap(token); }

 private:
  Task<VideoResult> run_source(const VideoToken& token) {
    return run_on<VideoResult>(executor_, token, "source", metrics_,
                               []() -> Task<VideoResult> { co_return VideoResult::success({}); });
  }

  Task<VideoResult> run_slow(const VideoToken& token) {
    return run_on<VideoResult>(executor_, token, "slow", metrics_,
                               [this, &token]() -> Task<VideoResult> {
                                 PhaseTimer upstream(metrics_);
                                 VideoResult up = co_await run_source(token);
                                 upstream.record(WaitPhase::upstream, "slow", token.context);
                                 if (up.status != ExecStatus::ok) {
                                   co_return up;
                                 }
                                 ManualClock::advance(slow_delay_);
                                 co_return VideoResult::success({});
                               });
  }

  Task<VideoResult> run_tap(const VideoToken& token) {
    return run_on<VideoResult>(executor_, token, "tap", metrics_,
                               [this, &token]() -> Task<VideoResult> {
                                 PhaseTimer upstream(metrics_);
                                 VideoResult up = co_await run_slow(token);
                                 upstream.record(WaitPhase::upstream, "tap", token.context);
                                 if (up.status != ExecStatus::ok) {
                                   co_return up;
                                 }
                                 if (seen_ != nullptr) {
                                   seen_->push_back(token.context.id);
                                 }
                                 co_return VideoResult::success({});
                               });
  }

  InlineExecutor& executor_;
  std::chrono::nanoseconds slow_delay_;
  std::vector<TokenId>* seen_;
  Metrics* metrics_ = nullptr;
};

VideoToken make_token(TokenId id,
                      std::chrono::nanoseconds timeline_ts = std::chrono::nanoseconds::zero()) {
  VideoToken token;
  token.context.id = id;
  token.context.epoch = 3;
  token.timeline_ts = timeline_ts;
  return token;
}

const PhaseSample* find_phase(const RecordingSink& sink, WaitPhase phase, std::string_view node) {
  for (const PhaseSample& sample : sink.samples()) {
    if (sample.phase == phase && sample.node == node) {
      return &sample;
    }
  }
  return nullptr;
}

}  // namespace

TEST(Observability, WallAndUpstreamAreAttributedToNodes) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  RunOnChain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.set_metrics(&metrics);

  const VideoResult result = sync_wait(chain.execute(make_token(7)));
  EXPECT_EQ(result.status, ExecStatus::ok);

  const PhaseSample* source_wall = find_phase(sink, WaitPhase::wall, "source");
  const PhaseSample* slow_wall = find_phase(sink, WaitPhase::wall, "slow");
  const PhaseSample* tap_wall = find_phase(sink, WaitPhase::wall, "tap");
  const PhaseSample* slow_upstream = find_phase(sink, WaitPhase::upstream, "slow");
  const PhaseSample* tap_upstream = find_phase(sink, WaitPhase::upstream, "tap");

  ASSERT_TRUE(source_wall != nullptr);
  ASSERT_TRUE(slow_wall != nullptr);
  ASSERT_TRUE(tap_wall != nullptr);
  ASSERT_TRUE(slow_upstream != nullptr);
  ASSERT_TRUE(tap_upstream != nullptr);

  // 每个节点各一条 wall；除源头外各一条 upstream。
  EXPECT_EQ(sink.samples().size(), static_cast<std::size_t>(5));
  EXPECT_EQ(source_wall->duration, 0ns);
  EXPECT_EQ(slow_wall->duration, 20ms);
  EXPECT_EQ(tap_wall->duration, 20ms);
  EXPECT_EQ(slow_upstream->duration, 0ns);
  EXPECT_EQ(tap_upstream->duration, 20ms);

  EXPECT_EQ(slow_wall->token_id, TokenId{7});
  EXPECT_EQ(slow_wall->epoch, std::uint64_t{3});
  EXPECT_EQ(slow_upstream->token_id, TokenId{7});
}

TEST(Observability, ExclusiveTimeLocatesSlowNode) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  RunOnChain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.set_metrics(&metrics);

  sync_wait(chain.execute(make_token(1)));

  // 排他耗时 = wall - upstream：只有 slow 显著，其余节点为 0。
  const auto exclusive = [&sink](std::string_view node) {
    const PhaseSample* wall = find_phase(sink, WaitPhase::wall, node);
    const PhaseSample* upstream = find_phase(sink, WaitPhase::upstream, node);
    const std::chrono::nanoseconds waited =
        upstream != nullptr ? upstream->duration : std::chrono::nanoseconds::zero();
    return wall != nullptr ? wall->duration - waited : std::chrono::nanoseconds::zero();
  };

  EXPECT_EQ(exclusive("source"), 0ns);
  EXPECT_EQ(exclusive("slow"), 20ms);
  EXPECT_EQ(exclusive("tap"), 0ns);
}

TEST(Observability, PresentPhaseIsAttributedToSink) {
  ManualClock::reset();
  InlineExecutor executor;
  FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 4);
  ClockAdvancingPresenter presenter(5ms);

  PreviewSink preview_sink("preview", executor, presenter);
  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  preview_sink.set_metrics(&metrics);

  auto handle = pool.acquire();
  *handle.as<int>() = 1;
  const VideoResult result = sync_wait(
      preview_sink.consume(make_token(1), VideoResult::success(FrameRef(std::move(handle)))));
  EXPECT_EQ(result.status, ExecStatus::ok);

  const PhaseSample* present = find_phase(sink, WaitPhase::present, "preview");
  ASSERT_TRUE(present != nullptr);
  EXPECT_EQ(present->duration, 5ms);
}

TEST(Observability, DetachingMetricsStopsCollection) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  RunOnChain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.set_metrics(&metrics);
  sync_wait(chain.execute(make_token(1)));
  EXPECT_FALSE(sink.samples().empty());

  sink.clear();
  chain.set_metrics(nullptr);
  sync_wait(chain.execute(make_token(2)));
  EXPECT_TRUE(sink.samples().empty());
}

TEST(Observability, FrameSequenceIdenticalWithCollectionOnAndOff) {
  ManualClock::reset();
  InlineExecutor plain_executor;
  InlineExecutor traced_executor;

  std::vector<TokenId> plain_seen;
  std::vector<TokenId> traced_seen;
  RunOnChain plain(plain_executor, 20ms, &plain_seen);
  RunOnChain traced(traced_executor, 20ms, &traced_seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  traced.set_metrics(&metrics);

  std::vector<ExecStatus> plain_status;
  std::vector<ExecStatus> traced_status;
  for (TokenId id = 0; id < 6; ++id) {
    plain_status.push_back(sync_wait(plain.execute(make_token(id))).status);
    traced_status.push_back(sync_wait(traced.execute(make_token(id))).status);
  }

  EXPECT_EQ(plain_seen, traced_seen);
  EXPECT_EQ(plain_status, traced_status);
  EXPECT_FALSE(sink.samples().empty());
}
