// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/effect_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::ClipId;
using mediaflow::core::EffectStage;
using mediaflow::core::Executor;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::FlowError;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::LayerSample;
using mediaflow::core::OrderedLayers;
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

struct SampleSpec {
  ClipId clip;
  std::uint32_t layer;
  int value;
};

struct RenderedLayer {
  std::uint32_t layer = 0;
  TrackId track = 0;
  ClipId clip = 0;
  int value = 0;
};

// 控制轨道「完成」的先后：releaser 按指定顺序放行，轨道放行后产出并记录，
// 下一个轨道只有在记录出现后才被放行，因此完成顺序是确定的。
class CompletionGate {
 public:
  bool wait_turn(TrackId track) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5),
                               [this, track] { return released_[track]; });
  }

  void finish(TrackId track) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      order_.push_back(track);
    }
    condition_.notify_all();
  }

  void release(TrackId track) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_[track] = true;
    }
    condition_.notify_all();
  }

  bool await_finished(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5),
                               [this, count] { return order_.size() >= count; });
  }

  std::vector<TrackId> order() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return order_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::array<bool, 3> released_{false, false, false};
  std::vector<TrackId> order_;
};

class GatedTrackStage final : public VideoStage {
 public:
  GatedTrackStage(std::string_view name, Executor& executor, TrackId track,
                  std::vector<SampleSpec> specs, CompletionGate& gate)
      : VideoStage(name, executor), track_(track), specs_(std::move(specs)), gate_(gate) {}

 protected:
  Task<VideoResult> on_execute(const VideoToken&) override {
    if (!gate_.wait_turn(track_)) {
      co_return VideoResult::failed(StageError::invalid_flow);
    }

    std::vector<LayerSample> samples;
    samples.reserve(specs_.size());
    for (const SampleSpec& spec : specs_) {
      LayerSample sample;
      sample.frame = make_frame(spec.value);
      sample.track = track_;
      sample.clip = spec.clip;
      sample.layer = spec.layer;
      samples.push_back(std::move(sample));
    }

    gate_.finish(track_);
    co_return VideoResult::success(std::move(samples));
  }

 private:
  TrackId track_;
  std::vector<SampleSpec> specs_;
  CompletionGate& gate_;
};

class RecordingEffectStage final : public EffectStage {
 public:
  using EffectStage::EffectStage;

  std::size_t render_calls = 0;
  std::size_t observed_tracks = 0;
  std::vector<RenderedLayer> rendered;

 protected:
  Task<VideoResult> on_render(const VideoToken&, const std::vector<TrackResult>& tracks,
                              const OrderedLayers& layers,
                              const mediaflow::core::EffectParams*) override {
    ++render_calls;
    observed_tracks = tracks.size();

    rendered.clear();
    rendered.reserve(layers.size());
    for (const LayerSample* sample : layers) {
      RenderedLayer entry;
      entry.layer = sample->layer;
      entry.track = sample->track;
      entry.clip = sample->clip;
      entry.value = *sample->frame.as<int>();
      rendered.push_back(entry);
    }

    co_return VideoResult::success(make_frame(999));
  }
};

struct FlowRun {
  bool built_ok = false;
  std::vector<TrackId> completion;
  std::vector<RenderedLayer> rendered;
  std::size_t render_calls = 0;
  std::size_t observed_tracks = 0;
  StageStatus status = StageStatus::missing;
};

FlowRun run_once(const std::array<TrackId, 3>& release_order) {
  ThreadPoolExecutor pool(5);
  SerialExecutor effect_strand(pool);
  // 每条轨道使用独立 strand，避免 schedule_on(pool) 的快速路径把轨道处理
  // 内联到效果阶段的 strand 上，从而真正并行地产生不同完成顺序。
  SerialExecutor track_strand0(pool);
  SerialExecutor track_strand1(pool);
  SerialExecutor track_strand2(pool);
  CompletionGate gate;

  VideoFlowBuilder builder;
  auto& track0 = builder.add_stage<GatedTrackStage>(
      "track-0", track_strand0, 0, std::vector<SampleSpec>{{900, 7, 900}, {800, 7, 800}}, gate);
  auto& track1 = builder.add_stage<GatedTrackStage>(
      "track-1", track_strand1, 1, std::vector<SampleSpec>{{300, 1, 1300}}, gate);
  auto& track2 = builder.add_stage<GatedTrackStage>(
      "track-2", track_strand2, 2, std::vector<SampleSpec>{{200, 1, 1200}}, gate);

  const std::vector<TrackId> tracks{0, 1, 2};
  auto& effect = builder.add_stage<RecordingEffectStage>("effect", effect_strand, tracks);

  const bool wired = builder.connect(track0, effect) == FlowError::none &&
                     builder.connect(track1, effect) == FlowError::none &&
                     builder.connect(track2, effect) == FlowError::none &&
                     builder.set_output(effect) == FlowError::none;

  auto built = builder.build();

  FlowRun run;
  run.built_ok = wired && built.ok();
  if (!run.built_ok) {
    return run;
  }

  std::thread releaser([&gate, &release_order] {
    for (std::size_t index = 0; index < release_order.size(); ++index) {
      gate.release(release_order[index]);
      gate.await_finished(index + 1);
    }
  });

  VideoToken token;
  token.active_tracks = tracks;
  const VideoResult result = wait_on(effect_strand, built.flow.execute(token));
  releaser.join();

  run.completion = gate.order();
  run.rendered = effect.rendered;
  run.render_calls = effect.render_calls;
  run.observed_tracks = effect.observed_tracks;
  run.status = result.status;
  return run;
}

void expect_render_order(const std::vector<RenderedLayer>& rendered,
                         const std::array<int, 4>& expected_values) {
  ASSERT_EQ(rendered.size(), expected_values.size());
  for (std::size_t index = 0; index < expected_values.size(); ++index) {
    EXPECT_EQ(rendered[index].value, expected_values[index]);
  }
}

}  // namespace

TEST(EffectStage, SortsLayersByLayerThenTrackThenClip) {
  const FlowRun run = run_once(std::array<TrackId, 3>{0, 1, 2});

  ASSERT_TRUE(run.built_ok);
  EXPECT_EQ(run.status, StageStatus::ok);
  EXPECT_EQ(run.render_calls, static_cast<std::size_t>(1));
  EXPECT_EQ(run.observed_tracks, static_cast<std::size_t>(3));
  expect_render_order(run.rendered, std::array<int, 4>{1300, 1200, 800, 900});

  ASSERT_EQ(run.rendered.size(), static_cast<std::size_t>(4));

  // layer 1 优先；同 layer 下 track 1 在 track 2 之前。
  EXPECT_EQ(run.rendered[0].layer, static_cast<std::uint32_t>(1));
  EXPECT_EQ(run.rendered[0].track, static_cast<TrackId>(1));
  EXPECT_EQ(run.rendered[0].clip, static_cast<ClipId>(300));

  EXPECT_EQ(run.rendered[1].layer, static_cast<std::uint32_t>(1));
  EXPECT_EQ(run.rendered[1].track, static_cast<TrackId>(2));
  EXPECT_EQ(run.rendered[1].clip, static_cast<ClipId>(200));

  // 同 layer、同 track 时按 clip 升序，即使轨道内产出顺序相反。
  EXPECT_EQ(run.rendered[2].layer, static_cast<std::uint32_t>(7));
  EXPECT_EQ(run.rendered[2].track, static_cast<TrackId>(0));
  EXPECT_EQ(run.rendered[2].clip, static_cast<ClipId>(800));

  EXPECT_EQ(run.rendered[3].layer, static_cast<std::uint32_t>(7));
  EXPECT_EQ(run.rendered[3].track, static_cast<TrackId>(0));
  EXPECT_EQ(run.rendered[3].clip, static_cast<ClipId>(900));
}

TEST(EffectStage, RenderOrderIsIndependentOfCompletionOrder) {
  const FlowRun forward = run_once(std::array<TrackId, 3>{0, 1, 2});
  const FlowRun reverse = run_once(std::array<TrackId, 3>{2, 1, 0});

  ASSERT_TRUE(forward.built_ok);
  ASSERT_TRUE(reverse.built_ok);

  // 两次运行的轨道完成顺序确实不同。
  EXPECT_EQ(forward.completion, (std::vector<TrackId>{0, 1, 2}));
  EXPECT_EQ(reverse.completion, (std::vector<TrackId>{2, 1, 0}));

  // 但渲染顺序完全一致，且与两次完成顺序都不相同。
  expect_render_order(forward.rendered, std::array<int, 4>{1300, 1200, 800, 900});
  expect_render_order(reverse.rendered, std::array<int, 4>{1300, 1200, 800, 900});
}
