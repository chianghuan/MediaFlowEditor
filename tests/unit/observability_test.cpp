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
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace std::chrono_literals;

using mediaflow::core::byte_buffer_traits;
using mediaflow::core::Executor;
using mediaflow::core::VideoFlow;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::VideoFlowBuildResult;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::IFramePresenter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::LayerSample;
using mediaflow::core::Metrics;
using mediaflow::core::MetricsSink;
using mediaflow::core::PhaseSample;
using mediaflow::core::PreviewSinkStage;
using mediaflow::core::VideoStage;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::sync_wait;
using mediaflow::core::Task;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenId;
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

// 固定延迟阶段：延迟通过推进手动时钟表达，用于模拟慢节点。
class DelayStage final : public VideoStage {
 public:
  DelayStage(std::string_view name, Executor& executor, std::chrono::nanoseconds delay,
             std::vector<TokenId>* seen = nullptr)
      : VideoStage(name, executor), delay_(delay), seen_(seen) {}

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    if (!inputs().empty()) {
      VideoResult upstream = co_await execute_input(0, token);
      if (upstream.status != StageStatus::ok) {
        co_return upstream;
      }
    }
    if (seen_ != nullptr) {
      seen_->push_back(token.context.id);
    }
    ManualClock::advance(delay_);
    co_return VideoResult::success(std::vector<LayerSample>{});
  }

 private:
  std::chrono::nanoseconds delay_;
  std::vector<TokenId>* seen_;
};

class FrameSourceStage final : public VideoStage {
 public:
  FrameSourceStage(std::string_view name, Executor& executor, FrameBufferPool& pool)
      : VideoStage(name, executor), pool_(pool) {}

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    auto handle = pool_.acquire();
    *handle.as<int>() = 1;
    co_return VideoResult::success(FrameRef(std::move(handle)));
  }

 private:
  FrameBufferPool& pool_;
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

// source -> slow -> tap 三点链，用于验证归因。
struct Chain {
  Chain(InlineExecutor& executor, std::chrono::nanoseconds slow_delay,
        std::vector<TokenId>* seen) {
    VideoFlowBuilder builder;
    auto& source =
        builder.add_stage<DelayStage>("source", executor, std::chrono::nanoseconds::zero());
    auto& slow = builder.add_stage<DelayStage>("slow", executor, slow_delay);
    auto& tap =
        builder.add_stage<DelayStage>("tap", executor, std::chrono::nanoseconds::zero(), seen);
    builder.connect(source, slow);
    builder.connect(slow, tap);
    builder.set_output(tap);

    VideoFlowBuildResult built = builder.build();
    EXPECT_TRUE(built.ok());
    flow = std::move(built.flow);
  }

  VideoFlow flow;
};

VideoToken make_token(TokenId id, std::chrono::nanoseconds timeline_ts = std::chrono::nanoseconds::zero()) {
  VideoToken token;
  token.context.id = id;
  token.context.epoch = 3;
  token.timeline_ts = timeline_ts;
  return token;
}

const PhaseSample* find_phase(const RecordingSink& sink, WaitPhase phase, std::string_view stage) {
  for (const PhaseSample& sample : sink.samples()) {
    if (sample.phase == phase && sample.stage == stage) {
      return &sample;
    }
  }
  return nullptr;
}

}  // namespace

TEST(Observability, WallAndUpstreamAreAttributedToStages) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  Chain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.flow.set_metrics(&metrics);

  const VideoResult result = sync_wait(chain.flow.execute(make_token(7)));
  EXPECT_EQ(result.status, StageStatus::ok);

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

  // 每个阶段各一条 wall；除源头外各一条 upstream。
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

TEST(Observability, ExclusiveTimeLocatesSlowStage) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  Chain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.flow.set_metrics(&metrics);

  sync_wait(chain.flow.execute(make_token(1)));

  // 排他耗时 = wall - upstream：只有 slow 显著，其余阶段为 0。
  const auto exclusive = [&sink](std::string_view stage) {
    const PhaseSample* wall = find_phase(sink, WaitPhase::wall, stage);
    const PhaseSample* upstream = find_phase(sink, WaitPhase::upstream, stage);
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

  VideoFlowBuilder builder;
  auto& source = builder.add_stage<FrameSourceStage>("source", executor, pool);
  auto& sink_stage = builder.add_stage<PreviewSinkStage>("preview", executor, presenter);
  builder.connect(source, sink_stage);
  builder.set_output(sink_stage);
  VideoFlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());
  VideoFlow flow = std::move(built.flow);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  flow.set_metrics(&metrics);

  const VideoResult result = sync_wait(flow.execute(make_token(1)));
  EXPECT_EQ(result.status, StageStatus::ok);

  const PhaseSample* present = find_phase(sink, WaitPhase::present, "preview");
  ASSERT_TRUE(present != nullptr);
  EXPECT_EQ(present->duration, 5ms);
}

TEST(Observability, DetachingMetricsStopsCollection) {
  ManualClock::reset();
  InlineExecutor executor;
  std::vector<TokenId> seen;
  Chain chain(executor, 20ms, &seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  chain.flow.set_metrics(&metrics);
  sync_wait(chain.flow.execute(make_token(1)));
  EXPECT_FALSE(sink.samples().empty());

  sink.clear();
  chain.flow.set_metrics(nullptr);
  sync_wait(chain.flow.execute(make_token(2)));
  EXPECT_TRUE(sink.samples().empty());
}

TEST(Observability, FrameSequenceIdenticalWithCollectionOnAndOff) {
  ManualClock::reset();
  InlineExecutor plain_executor;
  InlineExecutor traced_executor;

  std::vector<TokenId> plain_seen;
  std::vector<TokenId> traced_seen;
  Chain plain(plain_executor, 20ms, &plain_seen);
  Chain traced(traced_executor, 20ms, &traced_seen);

  RecordingSink sink;
  Metrics metrics(sink, &ManualClock::now);
  traced.flow.set_metrics(&metrics);

  std::vector<StageStatus> plain_status;
  std::vector<StageStatus> traced_status;
  for (TokenId id = 0; id < 6; ++id) {
    plain_status.push_back(sync_wait(plain.flow.execute(make_token(id))).status);
    traced_status.push_back(sync_wait(traced.flow.execute(make_token(id))).status);
  }

  EXPECT_EQ(plain_seen, traced_seen);
  EXPECT_EQ(plain_status, traced_status);
  EXPECT_FALSE(sink.samples().empty());
}
