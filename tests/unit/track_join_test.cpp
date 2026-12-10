// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/core/runtime/track_join.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::ClipId;
using mediaflow::core::Executor;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::InlineExecutor;
using mediaflow::core::LayerSample;
using mediaflow::core::SerialExecutor;
using mediaflow::core::VideoStage;
using mediaflow::core::StageError;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Task;
using mediaflow::core::ThreadPoolExecutor;
using mediaflow::core::VideoToken;
using mediaflow::core::TrackId;
using mediaflow::core::TrackResult;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::join_tracks;
using mediaflow::test::wait_on;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 16);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

LayerSample make_sample(TrackId track, ClipId clip, std::uint32_t layer, double alpha, int value) {
  LayerSample sample;
  sample.frame = make_frame(value);
  sample.track = track;
  sample.clip = clip;
  sample.layer = layer;
  sample.alpha = alpha;
  sample.transform.scale_x = alpha;
  sample.transform.translate_y = static_cast<double>(layer);
  return sample;
}

// 轨道末端阶段：产出 sample_count 个图层样本（2 个代表转场 A/B）。
class TrackStage final : public VideoStage {
 public:
  TrackStage(std::string_view name, Executor& executor, TrackId track, std::uint32_t layer,
             std::size_t sample_count)
      : VideoStage(name, executor), track_(track), layer_(layer), sample_count_(sample_count) {}

  int calls = 0;
  std::vector<VideoToken> tokens;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    ++calls;
    tokens.push_back(token);

    std::vector<LayerSample> samples;
    samples.reserve(sample_count_);
    for (std::size_t index = 0; index < sample_count_; ++index) {
      samples.push_back(make_sample(track_, 100 + track_,
                                    layer_ + static_cast<std::uint32_t>(index),
                                    1.0 - 0.25 * static_cast<double>(index),
                                    static_cast<int>(track_ * 10 + index)));
    }
    co_return VideoResult::success(std::move(samples));
  }

 private:
  TrackId track_;
  std::uint32_t layer_;
  std::size_t sample_count_;
};

// 汇合阶段：调用 join_tracks 并把结果留给测试检查。
class JoinProbeStage final : public VideoStage {
 public:
  JoinProbeStage(std::string_view name, Executor& executor, std::vector<TrackId> tracks)
      : VideoStage(name, executor), tracks_(std::move(tracks)) {}

  std::vector<TrackResult> results;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    results = co_await join_tracks(*this, tracks_, token);
    co_return VideoResult::success(make_frame(999));
  }

 private:
  std::vector<TrackId> tracks_;
};

// 并行验证用屏障：N 个轨道都进入 on_execute 后才一起放行。
// 若轨道被串行执行，超时返回 false，测试失败而不是永久挂起。
class StartBarrier {
 public:
  explicit StartBarrier(std::size_t parties) : parties_(parties) {}

  bool arrive_and_wait(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    if (arrived_ >= parties_) {
      condition_.notify_all();
      return true;
    }
    return condition_.wait_for(lock, timeout, [this] { return arrived_ >= parties_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable condition_;
  std::size_t parties_;
  std::size_t arrived_ = 0;
};

class BarrierTrackStage final : public VideoStage {
 public:
  BarrierTrackStage(std::string_view name, Executor& executor, TrackId track, StartBarrier& barrier)
      : VideoStage(name, executor), track_(track), barrier_(barrier) {}

  int calls = 0;
  bool barrier_ok = false;

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    ++calls;
    barrier_ok = barrier_.arrive_and_wait(std::chrono::seconds(5));
    if (!barrier_ok) {
      co_return VideoResult::failed(StageError::invalid_flow);
    }
    co_return VideoResult::success(
        std::vector<LayerSample>{make_sample(track_, 200 + track_, 20 + track_, 1.0,
                                             static_cast<int>(track_))});
  }

 private:
  TrackId track_;
  StartBarrier& barrier_;
};

}  // namespace

TEST(TrackJoin, FansOutActiveTracksAndPreservesLayerMetadata) {
  InlineExecutor executor;
  VideoFlowBuilder builder;
  auto& track0 = builder.add_stage<TrackStage>("track-0", executor, 0, 10, 2);  // 转场 A/B
  auto& track1 = builder.add_stage<TrackStage>("track-1", executor, 1, 11, 1);
  auto& track2 = builder.add_stage<TrackStage>("track-2", executor, 2, 12, 1);

  std::vector<TrackId> tracks{0, 1, 2};
  auto& join = builder.add_stage<JoinProbeStage>("join", executor, tracks);
  ASSERT_EQ(builder.connect(track0, join), FlowError::none);
  ASSERT_EQ(builder.connect(track1, join), FlowError::none);
  ASSERT_EQ(builder.connect(track2, join), FlowError::none);
  ASSERT_EQ(builder.set_output(join), FlowError::none);

  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  VideoToken token;
  token.context.id = 7;
  token.context.epoch = 3;
  token.timeline_ts = std::chrono::milliseconds(40);
  token.context.speed = 2.0;
  token.context.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
  token.active_tracks = {0, 2};

  const VideoResult output = mediaflow::core::sync_wait(built.flow.execute(token));
  EXPECT_EQ(output.status, StageStatus::ok);

  // 结果顺序始终等于连接顺序（tracks），与完成顺序无关。
  ASSERT_EQ(join.results.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(join.results[0].track, static_cast<TrackId>(0));
  EXPECT_EQ(join.results[1].track, static_cast<TrackId>(1));
  EXPECT_EQ(join.results[2].track, static_cast<TrackId>(2));
  EXPECT_EQ(join.results[0].result.status, StageStatus::ok);
  EXPECT_EQ(join.results[1].result.status, StageStatus::missing);
  EXPECT_EQ(join.results[2].result.status, StageStatus::ok);

  // 未活动的轨道不执行链，直接返回空结果。
  EXPECT_EQ(track0.calls, 1);
  EXPECT_EQ(track1.calls, 0);
  EXPECT_EQ(track2.calls, 1);
  EXPECT_TRUE(join.results[1].samples().empty());

  // 转场轨道返回两个图层样本，元数据完整（track / clip / layer / alpha / transform）。
  const std::vector<LayerSample>& transition = join.results[0].samples();
  ASSERT_EQ(transition.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(transition[0].track, static_cast<TrackId>(0));
  EXPECT_EQ(transition[0].clip, static_cast<ClipId>(100));
  EXPECT_EQ(transition[0].layer, static_cast<std::uint32_t>(10));
  EXPECT_NEAR(transition[0].alpha, 1.0, 1e-9);
  EXPECT_NEAR(transition[0].transform.scale_x, 1.0, 1e-9);
  EXPECT_NEAR(transition[0].transform.translate_y, 10.0, 1e-9);
  ASSERT_TRUE(transition[0].frame.valid());
  EXPECT_EQ(*transition[0].frame.as<int>(), 0);

  EXPECT_EQ(transition[1].track, static_cast<TrackId>(0));
  EXPECT_EQ(transition[1].clip, static_cast<ClipId>(100));
  EXPECT_EQ(transition[1].layer, static_cast<std::uint32_t>(11));
  EXPECT_NEAR(transition[1].alpha, 0.75, 1e-9);
  EXPECT_NEAR(transition[1].transform.translate_y, 11.0, 1e-9);
  ASSERT_TRUE(transition[1].frame.valid());
  EXPECT_EQ(*transition[1].frame.as<int>(), 1);

  const std::vector<LayerSample>& single = join.results[2].samples();
  ASSERT_EQ(single.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(single[0].track, static_cast<TrackId>(2));
  EXPECT_EQ(single[0].clip, static_cast<ClipId>(102));
  EXPECT_EQ(single[0].layer, static_cast<std::uint32_t>(12));
  EXPECT_EQ(*single[0].frame.as<int>(), 20);

  // 子 token 共享父 token 的身份与时间，只收窄活动轨道。
  ASSERT_EQ(track0.tokens.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(track0.tokens[0].context.id, static_cast<mediaflow::core::TokenId>(7));
  EXPECT_EQ(track0.tokens[0].context.epoch, static_cast<std::uint64_t>(3));
  EXPECT_EQ(track0.tokens[0].timeline_ts, std::chrono::milliseconds(40));
  EXPECT_NEAR(track0.tokens[0].context.speed, 2.0, 1e-9);
  EXPECT_EQ(track0.tokens[0].context.deadline, token.context.deadline);
  ASSERT_EQ(track0.tokens[0].active_tracks.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(track0.tokens[0].active_tracks[0], static_cast<TrackId>(0));
}

TEST(TrackJoin, ExecutesAllActiveTracksInParallel) {
  constexpr std::size_t kTracks = 3;
  ThreadPoolExecutor pool(kTracks);
  SerialExecutor join_strand(pool);

  std::vector<std::unique_ptr<SerialExecutor>> track_strands;
  track_strands.reserve(kTracks);
  for (std::size_t index = 0; index < kTracks; ++index) {
    track_strands.push_back(std::make_unique<SerialExecutor>(pool));
  }

  StartBarrier barrier(kTracks);
  VideoFlowBuilder builder;
  std::vector<BarrierTrackStage*> stages;
  stages.reserve(kTracks);
  for (std::size_t index = 0; index < kTracks; ++index) {
    stages.push_back(&builder.add_stage<BarrierTrackStage>(
        "barrier-track", *track_strands[index], static_cast<TrackId>(index), barrier));
  }

  std::vector<TrackId> tracks{0, 1, 2};
  auto& join = builder.add_stage<JoinProbeStage>("join", join_strand, tracks);
  for (std::size_t index = 0; index < kTracks; ++index) {
    ASSERT_EQ(builder.connect(*stages[index], join), FlowError::none);
  }
  ASSERT_EQ(builder.set_output(join), FlowError::none);

  auto built = builder.build();
  ASSERT_TRUE(built.ok());

  VideoToken token;
  token.active_tracks = tracks;
  const VideoResult output = wait_on(join_strand, built.flow.execute(token));
  EXPECT_EQ(output.status, StageStatus::ok);

  // 三条轨道都先到达屏障再产出：串行执行会让屏障超时。
  for (std::size_t index = 0; index < kTracks; ++index) {
    EXPECT_EQ(stages[index]->calls, 1);
    EXPECT_TRUE(stages[index]->barrier_ok);
  }

  ASSERT_EQ(join.results.size(), kTracks);
  for (std::size_t index = 0; index < kTracks; ++index) {
    EXPECT_EQ(join.results[index].result.status, StageStatus::ok);
    ASSERT_EQ(join.results[index].samples().size(), static_cast<std::size_t>(1));
    EXPECT_EQ(join.results[index].samples()[0].track, static_cast<TrackId>(index));
    EXPECT_EQ(join.results[index].samples()[0].clip, static_cast<ClipId>(200 + index));
    EXPECT_EQ(join.results[index].samples()[0].layer,
              static_cast<std::uint32_t>(20 + index));
    EXPECT_EQ(*join.results[index].samples()[0].frame.as<int>(), static_cast<int>(index));
  }
}

TEST(TrackJoin, RejectsMoreThanTwoLayerSamples) {
  std::vector<LayerSample> samples(3);
  const VideoResult result = VideoResult::success(std::move(samples));
  EXPECT_EQ(result.status, StageStatus::failed);
  EXPECT_EQ(result.error, StageError::too_many_samples);
}
