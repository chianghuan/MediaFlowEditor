// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/effect_stage.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::Clip;
using mediaflow::core::ClipId;
using mediaflow::core::Executor;
using mediaflow::core::VideoFlowBuilder;
using mediaflow::core::VideoFlowCompiler;
using mediaflow::core::FlowError;
using mediaflow::core::VideoFlowUpdateResult;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::InlineExecutor;
using mediaflow::core::VideoStage;
using mediaflow::core::VideoResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Task;
using mediaflow::core::Timeline;
using mediaflow::core::VideoToken;
using mediaflow::core::TrackId;
using mediaflow::core::byte_buffer_traits;
using mediaflow::core::EffectParams;
using mediaflow::core::EffectParamsVersion;
using mediaflow::core::EffectStage;
using mediaflow::core::LayerTransform;
using mediaflow::core::OrderedLayers;
using mediaflow::core::TrackResult;

FrameBufferPool& test_frame_pool() {
  static FrameBufferPool pool(byte_buffer_traits(sizeof(int)), 16);
  return pool;
}

FrameRef make_frame(int value) {
  BufferHandle handle = test_frame_pool().acquire();
  *handle.as<int>() = value;
  return FrameRef(std::move(handle));
}

Clip make_clip(ClipId id, TrackId track, int start_ms) {
  Clip clip;
  clip.id = id;
  clip.track = track;
  clip.timeline_start = std::chrono::milliseconds(start_ms);
  clip.source_in = std::chrono::milliseconds(0);
  clip.source_out = std::chrono::milliseconds(1000);
  return clip;
}

// 链上的占位阶段：无上游时产出携带轨道值的帧，有上游时透传上游结果。
// 阶段与持有它的解码资源实例同寿命，指针不变即资源复用。
class ChainStage final : public VideoStage {
 public:
  ChainStage(std::string_view name, Executor& executor, int value)
      : VideoStage(name, executor), value_(value) {}

  int calls = 0;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    ++calls;
    if (inputs().empty()) {
      co_return VideoResult::success(make_frame(value_));
    }
    co_return co_await execute_input(0, token);
  }

 private:
  int value_;
};

// 记录拉取顺序的合成阶段。
class RecordingCompositor final : public VideoStage {
 public:
  RecordingCompositor(std::string_view name, Executor& executor) : VideoStage(name, executor) {}

  std::vector<int> received_values;

 protected:
  Task<VideoResult> on_execute(const VideoToken& token) override {
    received_values.clear();
    for (std::size_t index = 0; index < inputs().size(); ++index) {
      const VideoResult result = co_await execute_input(index, token);
      if (result.status == StageStatus::ok && result.frame.valid()) {
        received_values.push_back(*result.frame.as<int>());
      } else {
        received_values.push_back(-1);
      }
    }
    co_return VideoResult::success(make_frame(1000));
  }
};

// 记录每拍参数与物化结果的 EffectStage：轨道链只产帧，验证物化与版本读取。
class ParamsRecordingEffect final : public EffectStage {
 public:
  ParamsRecordingEffect(std::string_view name, Executor& executor, std::vector<TrackId> tracks,
                        const EffectParamsVersion* params)
      : EffectStage(name, executor, std::move(tracks), {}, params) {}

  std::size_t layers_seen = 0;
  double scale_seen = -1.0;

 protected:
  Task<VideoResult> on_render(const VideoToken&, const std::vector<TrackResult>&,
                              const OrderedLayers& layers, const EffectParams* params) override {
    layers_seen = layers.size();
    scale_seen = -1.0;
    if (params != nullptr) {
      if (const LayerTransform* transform = params->find(1, 7); transform != nullptr) {
        scale_seen = transform->scale_x;
      }
    }
    co_return VideoResult::success(make_frame(2000));
  }
};

struct FactoryLog {
  std::vector<TrackId> created_tracks;
  std::vector<VideoStage*> terminals;
  std::vector<TrackId> compositor_tracks;
};

// 驱动一个 token，返回合成阶段按输入顺序看到的结果值。
std::vector<int> execute_once(VideoFlowCompiler& compiler) {
  VideoToken token;
  token.timeline_ts = std::chrono::milliseconds(10);
  const VideoResult result = mediaflow::core::sync_wait(compiler.flow().execute(token));
  EXPECT_EQ(result.status, StageStatus::ok);
  const auto* compositor = static_cast<const RecordingCompositor*>(compiler.compositor());
  return compositor != nullptr ? compositor->received_values : std::vector<int>{};
}

}  // namespace

TEST(VideoFlowCompiler, BuildsOneChainPerTrackFeedingCompositor) {
  InlineExecutor executor;
  Timeline timeline;
  // 乱序添加：轨道 2 先出现，轨道 0 有两个片段（跨越不同时间段）。
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 2, 0)).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 0, 0)).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(3, 1, 0)).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(4, 0, 1000)).ok());

  FactoryLog log;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        const int value = static_cast<int>(track);
        auto& source = builder.add_stage<ChainStage>("track-source", executor, value);
        auto& output = builder.add_stage<ChainStage>("track-output", executor, value);
        if (builder.connect(source, output) != FlowError::none) {
          return nullptr;
        }
        log.created_tracks.push_back(track);
        log.terminals.push_back(&output);
        return &output;
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        log.compositor_tracks = tracks;
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  VideoFlowUpdateResult compiled = compiler.compile(timeline);
  ASSERT_TRUE(compiled.ok());

  // 每条轨道只编译一次，即使它包含多个片段；顺序为 TrackId 升序。
  EXPECT_EQ(compiled.tracks, (std::vector<TrackId>{0, 1, 2}));
  EXPECT_EQ(compiled.created_tracks, static_cast<std::size_t>(3));
  EXPECT_EQ(compiled.reused_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(log.created_tracks, (std::vector<TrackId>{0, 1, 2}));
  EXPECT_EQ(log.compositor_tracks, (std::vector<TrackId>{0, 1, 2}));

  // 每轨两条链阶段的链 + 一个合成阶段。
  EXPECT_EQ(compiler.flow().stage_count(), static_cast<std::size_t>(7));
  ASSERT_TRUE(compiler.compositor() != nullptr);
  EXPECT_EQ(compiler.flow().output(), compiler.compositor());
  EXPECT_EQ(compiled.compositor, compiler.compositor());

  // 三条轨道各自独立成链，末端按轨道升序汇入合成阶段。
  ASSERT_EQ(log.terminals.size(), static_cast<std::size_t>(3));
  EXPECT_NE(log.terminals[0], log.terminals[1]);
  EXPECT_NE(log.terminals[1], log.terminals[2]);
  EXPECT_NE(log.terminals[0], log.terminals[2]);
  const auto& compositor_inputs = compiler.compositor()->inputs();
  ASSERT_EQ(compositor_inputs.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(compositor_inputs[0], log.terminals[0]);
  EXPECT_EQ(compositor_inputs[1], log.terminals[1]);
  EXPECT_EQ(compositor_inputs[2], log.terminals[2]);

  // 一个 token 依次驱动三条链并在合成阶段汇合。
  const std::vector<int> values = execute_once(compiler);
  EXPECT_EQ(values, (std::vector<int>{0, 1, 2}));
}

TEST(VideoFlowCompiler, EmptyTimelineProducesCompositorOnly) {
  InlineExecutor executor;
  Timeline timeline;

  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        return &builder.add_stage<ChainStage>("track", executor, static_cast<int>(track));
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        EXPECT_EQ(tracks.size(), static_cast<std::size_t>(0));
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  const VideoFlowUpdateResult compiled = compiler.compile(timeline);
  ASSERT_TRUE(compiled.ok());
  EXPECT_EQ(compiled.tracks.size(), static_cast<std::size_t>(0));
  EXPECT_EQ(compiler.flow().stage_count(), static_cast<std::size_t>(1));
  EXPECT_EQ(compiler.flow().output(), compiler.compositor());
  EXPECT_TRUE(compiler.compositor()->inputs().empty());

  VideoToken token;
  const VideoResult result = mediaflow::core::sync_wait(compiler.flow().execute(token));
  EXPECT_EQ(result.status, StageStatus::ok);
}

TEST(VideoFlowCompiler, IgnoresTracksWhoseClipsAreAllOffline) {
  InlineExecutor executor;
  Timeline timeline;
  Clip offline = make_clip(1, 4, 0);
  offline.offline = true;
  ASSERT_TRUE(timeline.add_clip(offline).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 2, 0)).ok());

  FactoryLog log;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        log.created_tracks.push_back(track);
        return &builder.add_stage<ChainStage>("track", executor, static_cast<int>(track));
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        log.compositor_tracks = tracks;
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  const VideoFlowUpdateResult compiled = compiler.compile(timeline);
  ASSERT_TRUE(compiled.ok());
  // 离线轨道不建链，也不进入合成输入；在线轨道保持原样。
  EXPECT_EQ(compiled.tracks, (std::vector<TrackId>{2}));
  EXPECT_EQ(log.created_tracks, (std::vector<TrackId>{2}));
  EXPECT_EQ(log.compositor_tracks, (std::vector<TrackId>{2}));
  EXPECT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(1));
}

TEST(VideoFlowCompiler, ReportsTrackFactoryFailure) {
  InlineExecutor executor;
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 4, 0)).ok());

  VideoFlowCompiler compiler(
      [](VideoFlowBuilder&, TrackId) -> VideoStage* { return nullptr; },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>&) -> VideoStage* {
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  const VideoFlowUpdateResult compiled = compiler.compile(timeline);
  EXPECT_FALSE(compiled.ok());
  EXPECT_EQ(compiled.error, FlowError::unknown_stage);
  EXPECT_TRUE(compiled.compositor == nullptr);
  EXPECT_TRUE(compiler.flow().empty());
}

TEST(VideoFlowCompiler, ReusesChainsWhenEditsDoNotChangeTracks) {
  InlineExecutor executor;
  FactoryLog log;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        const int value = static_cast<int>(track);
        auto& source = builder.add_stage<ChainStage>("track-source", executor, value);
        auto& output = builder.add_stage<ChainStage>("track-output", executor, value);
        if (builder.connect(source, output) != FlowError::none) {
          return nullptr;
        }
        log.created_tracks.push_back(track);
        log.terminals.push_back(&output);
        return &output;
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        log.compositor_tracks = tracks;
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  Timeline initial;
  ASSERT_TRUE(initial.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(initial.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(initial.add_clip(make_clip(3, 2, 0)).ok());
  ASSERT_TRUE(compiler.compile(initial).ok());

  const std::vector<VideoStage*> original_terminals = log.terminals;
  const std::size_t original_stage_count = compiler.flow().stage_count();

  // 无关编辑：只移动轨道 0 的片段起点，轨道集合不变。
  Timeline edited;
  ASSERT_TRUE(edited.add_clip(make_clip(1, 0, 500)).ok());
  ASSERT_TRUE(edited.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(edited.add_clip(make_clip(3, 2, 0)).ok());

  const VideoFlowUpdateResult rebuilt = compiler.compile(edited);
  ASSERT_TRUE(rebuilt.ok());
  EXPECT_EQ(rebuilt.created_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(rebuilt.reused_tracks, static_cast<std::size_t>(3));
  EXPECT_EQ(rebuilt.removed_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(rebuilt.tracks, (std::vector<TrackId>{0, 1, 2}));

  // 工厂未被再次调用，阶段实例与图规模保持不变。
  EXPECT_EQ(log.created_tracks.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(compiler.flow().stage_count(), original_stage_count);
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(3));
  EXPECT_EQ(compiler.compositor()->inputs()[0], original_terminals[0]);
  EXPECT_EQ(compiler.compositor()->inputs()[1], original_terminals[1]);
  EXPECT_EQ(compiler.compositor()->inputs()[2], original_terminals[2]);

  const std::vector<int> values = execute_once(compiler);
  EXPECT_EQ(values, (std::vector<int>{0, 1, 2}));
}

TEST(VideoFlowCompiler, AddsAndRemovesOnlyAffectedChains) {
  InlineExecutor executor;
  FactoryLog log;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        const int value = static_cast<int>(track);
        auto& source = builder.add_stage<ChainStage>("track-source", executor, value);
        auto& output = builder.add_stage<ChainStage>("track-output", executor, value);
        if (builder.connect(source, output) != FlowError::none) {
          return nullptr;
        }
        log.created_tracks.push_back(track);
        log.terminals.push_back(&output);
        return &output;
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        log.compositor_tracks = tracks;
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  Timeline initial;
  ASSERT_TRUE(initial.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(initial.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(initial.add_clip(make_clip(3, 2, 0)).ok());
  ASSERT_TRUE(compiler.compile(initial).ok());
  const std::vector<VideoStage*> original_terminals = log.terminals;

  // 新增轨道 3：只新建这一条链，原有三条链的阶段指针不变。
  Timeline added;
  ASSERT_TRUE(added.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(added.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(added.add_clip(make_clip(3, 2, 0)).ok());
  ASSERT_TRUE(added.add_clip(make_clip(4, 3, 0)).ok());
  const VideoFlowUpdateResult add_result = compiler.compile(added);
  ASSERT_TRUE(add_result.ok());
  EXPECT_EQ(add_result.created_tracks, static_cast<std::size_t>(1));
  EXPECT_EQ(add_result.reused_tracks, static_cast<std::size_t>(3));
  EXPECT_EQ(add_result.removed_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(log.created_tracks.size(), static_cast<std::size_t>(4));
  EXPECT_EQ(compiler.flow().stage_count(), static_cast<std::size_t>(9));
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(4));
  EXPECT_EQ(compiler.compositor()->inputs()[0], original_terminals[0]);
  EXPECT_EQ(compiler.compositor()->inputs()[1], original_terminals[1]);
  EXPECT_EQ(compiler.compositor()->inputs()[2], original_terminals[2]);
  EXPECT_EQ(compiler.compositor()->inputs()[3], log.terminals[3]);
  EXPECT_EQ(execute_once(compiler), (std::vector<int>{0, 1, 2, 3}));

  // 删除轨道 1：只移除该链，其余链与合成阶段复用。
  Timeline removed;
  ASSERT_TRUE(removed.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(removed.add_clip(make_clip(3, 2, 0)).ok());
  ASSERT_TRUE(removed.add_clip(make_clip(4, 3, 0)).ok());
  const VideoFlowUpdateResult remove_result = compiler.compile(removed);
  ASSERT_TRUE(remove_result.ok());
  EXPECT_EQ(remove_result.created_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(remove_result.reused_tracks, static_cast<std::size_t>(3));
  EXPECT_EQ(remove_result.removed_tracks, static_cast<std::size_t>(1));
  EXPECT_EQ(remove_result.tracks, (std::vector<TrackId>{0, 2, 3}));
  EXPECT_EQ(compiler.flow().stage_count(), static_cast<std::size_t>(7));
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(3));
  EXPECT_EQ(compiler.compositor()->inputs()[0], original_terminals[0]);
  EXPECT_EQ(compiler.compositor()->inputs()[1], original_terminals[2]);
  EXPECT_EQ(compiler.compositor()->inputs()[2], log.terminals[3]);
  EXPECT_EQ(execute_once(compiler), (std::vector<int>{0, 2, 3}));

  // 重新加回轨道 1：新建该链，并按 TrackId 升序重接输入顺序。
  Timeline restored;
  ASSERT_TRUE(restored.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(restored.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(restored.add_clip(make_clip(3, 2, 0)).ok());
  ASSERT_TRUE(restored.add_clip(make_clip(4, 3, 0)).ok());
  const VideoFlowUpdateResult restore_result = compiler.compile(restored);
  ASSERT_TRUE(restore_result.ok());
  EXPECT_EQ(restore_result.created_tracks, static_cast<std::size_t>(1));
  EXPECT_EQ(restore_result.reused_tracks, static_cast<std::size_t>(3));
  EXPECT_EQ(restore_result.tracks, (std::vector<TrackId>{0, 1, 2, 3}));
  EXPECT_EQ(log.created_tracks.size(), static_cast<std::size_t>(5));
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(4));
  EXPECT_EQ(compiler.compositor()->inputs()[0], original_terminals[0]);
  EXPECT_EQ(compiler.compositor()->inputs()[1], log.terminals[4]);  // 重建的轨道 1
  EXPECT_EQ(compiler.compositor()->inputs()[2], original_terminals[2]);
  EXPECT_EQ(compiler.compositor()->inputs()[3], log.terminals[3]);
  EXPECT_EQ(execute_once(compiler), (std::vector<int>{0, 1, 2, 3}));
}

TEST(VideoFlowCompiler, SinkBecomesFlowOutput) {
  InlineExecutor executor;
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 0, 0)).ok());

  std::size_t sink_created = 0;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId) -> VideoStage* {
        return &builder.add_stage<ChainStage>("track", executor, 1);
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>&) -> VideoStage* {
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      },
      [&](VideoFlowBuilder& builder, VideoStage&) -> VideoStage* {
        ++sink_created;
        return &builder.add_stage<RecordingCompositor>("sink", executor);
      });

  const VideoFlowUpdateResult compiled = compiler.compile(timeline);
  ASSERT_TRUE(compiled.ok());
  ASSERT_TRUE(compiler.sink() != nullptr);
  EXPECT_EQ(compiled.sink, compiler.sink());
  EXPECT_EQ(compiler.flow().output(), compiler.sink());
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(1));
  ASSERT_EQ(compiler.sink()->inputs().size(), static_cast<std::size_t>(1));
  EXPECT_EQ(compiler.sink()->inputs()[0], compiler.compositor());
  EXPECT_EQ(compiler.flow().stage_count(), static_cast<std::size_t>(3));

  // 结构不变：汇点不重建，输出保持汇点。
  ASSERT_TRUE(compiler.compile(timeline).ok());
  EXPECT_EQ(sink_created, static_cast<std::size_t>(1));
  EXPECT_EQ(compiler.flow().output(), compiler.sink());
}

TEST(VideoFlowCompiler, RecreatesCompositorWhenTrackSetChanges) {
  InlineExecutor executor;
  std::vector<std::vector<TrackId>> compositor_tracks;
  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        return &builder.add_stage<ChainStage>("track", executor, static_cast<int>(track));
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        compositor_tracks.push_back(tracks);
        return &builder.add_stage<RecordingCompositor>("compositor", executor);
      });

  Timeline initial;
  ASSERT_TRUE(initial.add_clip(make_clip(1, 0, 0)).ok());
  ASSERT_TRUE(initial.add_clip(make_clip(2, 1, 0)).ok());
  ASSERT_TRUE(compiler.compile(initial).ok());

  Timeline added;
  added = initial;
  ASSERT_TRUE(added.add_clip(make_clip(3, 2, 0)).ok());
  const VideoFlowUpdateResult rebuilt = compiler.compile(added);
  ASSERT_TRUE(rebuilt.ok());

  // 轨道集合变化：合成阶段按新轨道列表重建，轨道链仍然复用。
  ASSERT_EQ(compositor_tracks.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(compositor_tracks[0], (std::vector<TrackId>{0, 1}));
  EXPECT_EQ(compositor_tracks[1], (std::vector<TrackId>{0, 1, 2}));
  EXPECT_EQ(rebuilt.created_tracks, static_cast<std::size_t>(1));
  EXPECT_EQ(rebuilt.reused_tracks, static_cast<std::size_t>(2));
  ASSERT_EQ(compiler.compositor()->inputs().size(), static_cast<std::size_t>(3));
  EXPECT_EQ(execute_once(compiler), (std::vector<int>{0, 1, 2}));
}

TEST(VideoFlowCompiler, ParamVersionSwapTakesEffectWithoutRebuild) {
  InlineExecutor executor;
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(7, 1, 0)).ok());

  EffectParamsVersion version;
  auto first = std::make_shared<EffectParams>();
  first->set(1, 7, LayerTransform{2.0, 2.0, 10.0, 20.0});
  version.publish(first);

  VideoFlowCompiler compiler(
      [&](VideoFlowBuilder& builder, TrackId track) -> VideoStage* {
        return &builder.add_stage<ChainStage>("track", executor, static_cast<int>(track));
      },
      [&](VideoFlowBuilder& builder, const std::vector<TrackId>& tracks) -> VideoStage* {
        return &builder.add_stage<ParamsRecordingEffect>("effect", executor, tracks, &version);
      });

  const VideoFlowUpdateResult compiled = compiler.compile(timeline);
  ASSERT_TRUE(compiled.ok());
  EXPECT_EQ(compiled.created_tracks, static_cast<std::size_t>(1));
  auto* effect = static_cast<ParamsRecordingEffect*>(compiler.compositor());
  ASSERT_TRUE(effect != nullptr);
  const std::size_t stage_count = compiler.flow().stage_count();

  VideoToken token;
  token.clip_plan = true;
  token.active_tracks = {1};
  mediaflow::core::ClipRequest request;
  request.track = 1;
  request.clip_id = 7;
  token.clips = {request};

  ASSERT_EQ(mediaflow::core::sync_wait(compiler.flow().execute(token)).status, StageStatus::ok);
  // 轨道链只产帧：EffectStage 物化出图层，并读到当前版本。
  EXPECT_EQ(effect->layers_seen, static_cast<std::size_t>(1));
  EXPECT_NEAR(effect->scale_seen, 2.0, 1e-9);

  // 在途执行持有的入口快照：换版本后仍是旧值。
  const EffectParamsVersion::Snapshot in_flight = version.acquire();
  ASSERT_TRUE(in_flight != nullptr);

  // 只替换参数版本，不调用 compile。
  auto second = std::make_shared<EffectParams>();
  second->set(1, 7, LayerTransform{0.5, 0.5, 0.0, 0.0});
  version.publish(second);

  EXPECT_NEAR(in_flight->find(1, 7)->scale_x, 2.0, 1e-9);
  ASSERT_EQ(mediaflow::core::sync_wait(compiler.flow().execute(token)).status, StageStatus::ok);
  EXPECT_NEAR(effect->scale_seen, 0.5, 1e-9);
  EXPECT_EQ(compiler.flow().stage_count(), stage_count);
  EXPECT_EQ(compiler.compositor(), static_cast<VideoStage*>(effect));

  // 结构未变：再次编译也只复用，不新建/移除。
  const VideoFlowUpdateResult rebuilt = compiler.compile(timeline);
  ASSERT_TRUE(rebuilt.ok());
  EXPECT_EQ(rebuilt.created_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(rebuilt.reused_tracks, static_cast<std::size_t>(1));
  EXPECT_EQ(rebuilt.removed_tracks, static_cast<std::size_t>(0));
  EXPECT_EQ(compiler.flow().stage_count(), stage_count);
}
