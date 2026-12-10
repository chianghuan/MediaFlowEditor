// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/effect_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::EffectStage;
using mediaflow::core::Executor;
using mediaflow::core::FallbackPolicy;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::InlineExecutor;
using mediaflow::core::LayerSample;
using mediaflow::core::OrderedLayers;
using mediaflow::core::VideoStage;
using mediaflow::core::StageError;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::sync_wait;
using mediaflow::core::Task;
using mediaflow::core::VideoToken;
using mediaflow::core::TrackFailure;
using mediaflow::core::TrackFailureSink;
using mediaflow::core::TrackFallbackConfig;
using mediaflow::core::TrackId;
using mediaflow::core::TrackResult;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 32);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

// 按预设状态产出：ok 输出一个图层样本，missing 返回空，failed 显式失败。
class ScriptedTrackStage final : public VideoStage {
 public:
  ScriptedTrackStage(std::string_view name, Executor& executor, TrackId track,
                     StageStatus status, std::uint32_t layer, int value)
      : VideoStage(name, executor),
        track_(track),
        status_(status),
        layer_(layer),
        value_(value) {}

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    if (status_ == StageStatus::failed) {
      co_return VideoResult::failed(StageError::execution_failed);
    }
    if (status_ == StageStatus::missing) {
      co_return VideoResult::missing();
    }

    LayerSample sample;
    sample.frame = make_frame(value_);
    sample.track = track_;
    sample.clip = 1;
    sample.layer = layer_;
    co_return VideoResult::success(std::vector<LayerSample>{std::move(sample)});
  }

 private:
  TrackId track_;
  StageStatus status_;
  std::uint32_t layer_;
  int value_;
};

class RecordingFailureSink final : public TrackFailureSink {
 public:
  std::vector<TrackFailure> failures;

  void on_track_failure(const VideoToken&, const TrackFailure& failure) override {
    failures.push_back(failure);
  }
};

class FallbackCompositor final : public EffectStage {
 public:
  FallbackCompositor(std::string_view name, Executor& executor, std::vector<TrackId> tracks,
                     TrackFallbackConfig config)
      : EffectStage(name, executor, std::move(tracks), config) {}

  std::size_t render_calls = 0;
  std::vector<StageStatus> observed;
  std::vector<int> rendered_values;
  std::vector<TrackId> rendered_tracks;

 protected:
  Task<VideoResult> on_render(const VideoToken&, const std::vector<TrackResult>& tracks,
                              const OrderedLayers& layers,
                              const mediaflow::core::EffectParams*) override {
    ++render_calls;

    observed.clear();
    observed.reserve(tracks.size());
    for (const TrackResult& track : tracks) {
      observed.push_back(track.result.status);
    }

    rendered_values.clear();
    rendered_tracks.clear();
    for (const LayerSample* sample : layers) {
      rendered_values.push_back(*sample->frame.as<int>());
      rendered_tracks.push_back(sample->track);
    }

    // 汇点始终产出帧：单轨失败不得导致整帧缺失。
    co_return VideoResult::success(make_frame(999));
  }

  std::optional<LayerSample> on_placeholder(const VideoToken&, const TrackResult& track) override {
    LayerSample sample;
    sample.frame = make_frame(7000 + static_cast<int>(track.track));
    sample.track = track.track;
    sample.clip = 2;
    sample.layer = 100;
    return sample;
  }
};

struct FallbackRun {
  bool built = false;
  StageStatus status = StageStatus::missing;
  bool has_frame = false;
  std::size_t render_calls = 0;
  std::vector<StageStatus> observed;
  std::vector<int> values;
  std::vector<TrackId> tracks;
  std::vector<TrackFailure> failures;
};

FallbackRun run_once(const std::array<StageStatus, 3>& track_statuses, FallbackPolicy policy) {
  InlineExecutor executor;
  RecordingFailureSink sink;

  VideoFlowBuilder builder;
  auto& track0 = builder.add_stage<ScriptedTrackStage>("track-0", executor, 0,
                                                       track_statuses[0], 5, 50);
  auto& track1 = builder.add_stage<ScriptedTrackStage>("track-1", executor, 1,
                                                       track_statuses[1], 9, 90);
  auto& track2 = builder.add_stage<ScriptedTrackStage>("track-2", executor, 2,
                                                       track_statuses[2], 1, 10);

  const std::vector<TrackId> tracks{0, 1, 2};
  TrackFallbackConfig config;
  config.policy = policy;
  config.failure_sink = &sink;
  auto& compositor =
      builder.add_stage<FallbackCompositor>("compositor", executor, tracks, config);

  const bool wired = builder.connect(track0, compositor) == FlowError::none &&
                     builder.connect(track1, compositor) == FlowError::none &&
                     builder.connect(track2, compositor) == FlowError::none &&
                     builder.set_output(compositor) == FlowError::none;

  auto built = builder.build();

  FallbackRun run;
  run.built = wired && built.ok();
  if (!run.built) {
    return run;
  }

  VideoToken token;
  token.active_tracks = tracks;
  VideoResult result = sync_wait(built.flow.execute(token));

  run.status = result.status;
  run.has_frame = result.frame.valid();
  run.render_calls = compositor.render_calls;
  run.observed = compositor.observed;
  run.values = compositor.rendered_values;
  run.tracks = compositor.rendered_tracks;
  run.failures = sink.failures;
  return run;
}

}  // namespace

TEST(TrackFallback, FailedTrackGetsPlaceholderAndIsObservable) {
  const FallbackRun run = run_once({StageStatus::ok, StageStatus::failed, StageStatus::ok},
                                   FallbackPolicy::placeholder);

  ASSERT_TRUE(run.built);
  EXPECT_EQ(run.status, StageStatus::ok);
  EXPECT_TRUE(run.has_frame);
  EXPECT_EQ(run.render_calls, static_cast<std::size_t>(1));
  EXPECT_EQ(run.observed,
            (std::vector<StageStatus>{StageStatus::ok, StageStatus::failed, StageStatus::ok}));

  // layer 1（track 2）-> layer 5（track 0）-> layer 100（track 1 占位）。
  EXPECT_EQ(run.values, (std::vector<int>{10, 50, 7001}));
  EXPECT_EQ(run.tracks, (std::vector<TrackId>{2, 0, 1}));

  ASSERT_EQ(run.failures.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(run.failures[0].track, static_cast<TrackId>(1));
  EXPECT_EQ(run.failures[0].error, StageError::execution_failed);
}

TEST(TrackFallback, SkipPolicyOmitsFailedTrackButKeepsFrame) {
  const FallbackRun run = run_once({StageStatus::ok, StageStatus::missing, StageStatus::failed},
                                   FallbackPolicy::skip);

  ASSERT_TRUE(run.built);
  EXPECT_EQ(run.status, StageStatus::ok);
  EXPECT_TRUE(run.has_frame);
  EXPECT_EQ(run.render_calls, static_cast<std::size_t>(1));
  EXPECT_EQ(run.observed,
            (std::vector<StageStatus>{StageStatus::ok, StageStatus::missing, StageStatus::failed}));

  // 失败轨道不产生占位；missing 轨道本来就没有图层。
  EXPECT_EQ(run.values, (std::vector<int>{50}));
  EXPECT_EQ(run.tracks, (std::vector<TrackId>{0}));

  // missing 不是失败，只有 failed 轨道进入观测端。
  ASSERT_EQ(run.failures.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(run.failures[0].track, static_cast<TrackId>(2));
  EXPECT_EQ(run.failures[0].error, StageError::execution_failed);
}

TEST(TrackFallback, AllTracksFailedStillProducesFrame) {
  const FallbackRun run = run_once(
      {StageStatus::failed, StageStatus::failed, StageStatus::failed}, FallbackPolicy::skip);

  ASSERT_TRUE(run.built);
  EXPECT_EQ(run.status, StageStatus::ok);
  EXPECT_TRUE(run.has_frame);
  EXPECT_EQ(run.render_calls, static_cast<std::size_t>(1));
  EXPECT_TRUE(run.values.empty());
  ASSERT_EQ(run.failures.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(run.failures[0].track, static_cast<TrackId>(0));
  EXPECT_EQ(run.failures[1].track, static_cast<TrackId>(1));
  EXPECT_EQ(run.failures[2].track, static_cast<TrackId>(2));
}
