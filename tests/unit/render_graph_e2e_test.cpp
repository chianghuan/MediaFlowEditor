// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/render_graph_evaluator.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#if defined(MEDIAFLOW_HAS_VULKAN)
#include "mediaflow/platform/vulkan/vulkan_renderer.hpp"
#endif
#include "support/test_framework.hpp"

namespace {

using namespace mediaflow::core;
using mediaflow::editor::EditorRuntime;
using mediaflow::editor::RenderGraphConfig;
using mediaflow::editor::RenderGraphEvaluator;
using mediaflow::editor::SourceEntry;
using mediaflow::pipeline::ClipSessionState;

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

Clip make_video_clip(ClipId id, TrackId track, SourceId src, std::int64_t tl_start_ms,
                     std::int64_t src_in_ms, std::int64_t src_out_ms) {
  Clip c;
  c.id = id;
  c.track = track;
  c.source = src;
  c.timeline_start = ms(tl_start_ms);
  c.source_in = ms(src_in_ms);
  c.source_out = ms(src_out_ms);
  c.speed = 1.0;
  return c;
}

}  // namespace

TEST(RenderGraphE2E, TwentyNonOverlappingTracksOnlyActivateCurrentClip) {
  const std::filesystem::path bbb =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  if (!std::filesystem::exists(bbb)) {
    return;
  }

  Timeline tl;
  std::unordered_map<SourceId, SourceEntry> sources;
  for (std::uint64_t i = 0; i < 20; ++i) {
    const SourceId src = i + 1;
    sources.emplace(src, SourceEntry{bbb.string()});
    ASSERT_TRUE(tl.add_clip(make_video_clip(i + 1, i, src, static_cast<std::int64_t>(i * 2000),
                                            0, 1500))
                    .ok());
  }

  EditorRuntime runtime;
  mediaflow::platform::common::DesktopCpuRenderer renderer;
  RenderGraphConfig cfg;
  cfg.session_config.soft_max_decoders = 12;
  RenderGraphEvaluator eval(runtime, renderer, cfg);
  eval.set_sources(sources);

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  // 在 t = 500ms 渲染 1 帧：20 条轨里只有 Track 0 (Clip 1) 真正打开解码器，其余 19 条全部保持 cold！
  const RenderPlan plan = build_render_plan(spec, ms(500));
  ASSERT_TRUE(validate_render_plan(plan));
  VideoToken tok;
  tok.timeline_ts = ms(500);
  const VideoResult res =
      sync_wait(execute_render_plan(plan, tok, eval, runtime.render));
  ASSERT_EQ(res.status, StageStatus::ok);
  ASSERT_TRUE(res.frame.valid());

  EXPECT_EQ(eval.session_stats().total_open_decoders(), std::size_t{1});
  EXPECT_EQ(eval.session_state(ClipId{1}), ClipSessionState::cooldown);
  for (ClipId id = 2; id <= 20; ++id) {
    EXPECT_EQ(eval.session_state(id), ClipSessionState::cold);
  }
  eval.shutdown();
}

TEST(RenderGraphE2E, SameSourceOverlapAndDiffSourceDryRunPrewarmOnRealMp4s) {
  const std::filesystem::path bbb =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  // 单轨 3 个片段：
  // - Clip 1 (bbb):    [0s, 3s)  source [0s, 3s)
  // - Clip 2 (bbb):    [2s, 5s)  source [5s, 8s)  <-- 与 Clip 1 同源交叠转场 [2s, 3s)！
  // - Clip 3 (sintel): [5s, 8s)  source [0s, 3s)  <-- 与 Clip 2 异源硬切于 5s！
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 1, 2000, 5000, 8000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(3, 0, 2, 5000, 0, 3000)).ok());

  EditorRuntime runtime;
  mediaflow::platform::common::DesktopCpuRenderer renderer;
  RenderGraphConfig cfg;
  cfg.prewarm_lookahead = std::chrono::milliseconds(2000);
  RenderGraphEvaluator eval(runtime, renderer, cfg);
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  // 1. t = 2.5s：同源交叠转场，两路独立解码 + 各自 ColorNorm + Transition(progress=0.5) 成功出图！
  const RenderPlan overlap_plan = build_render_plan(spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(overlap_plan));
  VideoToken tok1;
  tok1.timeline_ts = ms(2500);
  const VideoResult res1 =
      sync_wait(execute_render_plan(overlap_plan, tok1, eval, runtime.render));
  ASSERT_EQ(res1.status, StageStatus::ok);
  ASSERT_TRUE(res1.frame.valid());
  // 同源交叠必须持有 2 个独立会话（Clip 1 和 Clip 2），绝不共享导致 seek 抖动！
  EXPECT_EQ(eval.session_stats().total_open_decoders(), std::size_t{2});
  EXPECT_EQ(eval.session_state(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(eval.session_state(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::cold);

  // 2. t = 3.5s 触发 Dry-Run 预热（lookahead=2s -> 探测 5.5s）：自动把 Clip 3 (Sintel) 推入 warm_l1！
  eval.prewarm_dry_run(spec, ms(3500), +1, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(eval.session_state(ClipId{3}), ClipSessionState::warm_l1);

  // 3. t = 5.5s 跨入 Clip 3 (Sintel)：命中预热零重开零重配，成功出图！
  const RenderPlan sintel_plan = build_render_plan(spec, ms(5500));
  ASSERT_TRUE(validate_render_plan(sintel_plan));
  VideoToken tok2;
  tok2.timeline_ts = ms(5500);
  const VideoResult res2 =
      sync_wait(execute_render_plan(sintel_plan, tok2, eval, runtime.render));
  ASSERT_EQ(res2.status, StageStatus::ok);
  ASSERT_TRUE(res2.frame.valid());
  EXPECT_EQ(eval.session_stats().prewarm_hits, std::uint64_t{1});
  eval.shutdown();
}

#if defined(MEDIAFLOW_HAS_VULKAN)
TEST(RenderGraphE2E, VulkanGpuZeroReadbackOverlapTransitionAndDiffSourceSwitch) {
  const std::filesystem::path bbb =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests/data/media-720p/BigBuckBunny-720p-av.mp4";
  const std::filesystem::path sintel =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests/data/media-720p/Sintel-720p.mp4";
  if (!std::filesystem::exists(bbb) || !std::filesystem::exists(sintel)) {
    return;
  }

  mediaflow::platform::vulkan::VulkanRenderer vk_renderer;
  if (!vk_renderer.valid()) {
    return;
  }

  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_video_clip(1, 0, 1, 0, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_video_clip(2, 0, 2, 2000, 0, 3000)).ok());  // BBB + Sintel 交叠转场

  EditorRuntime runtime;
  RenderGraphConfig cfg;
  cfg.prefer_gpu_native_output = true;  // 全程 GPU native_texture 零回读！
  RenderGraphEvaluator eval(runtime, vk_renderer, cfg);
  eval.set_sources({{1, SourceEntry{bbb.string()}}, {2, SourceEntry{sintel.string()}}});

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.canvas_width = 1280;
  spec.canvas_height = 720;

  const RenderPlan plan = build_render_plan(spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(plan));
  VideoToken tok;
  tok.timeline_ts = ms(2500);
  const VideoResult res =
      sync_wait(execute_render_plan(plan, tok, eval, vk_renderer.context().executor()));
  ASSERT_EQ(res.status, StageStatus::ok);
  ASSERT_TRUE(res.frame.valid());

  const auto* out_tex = res.frame.as<mediaflow::hal::GpuTexture>();
  ASSERT_TRUE(out_tex != nullptr);
  EXPECT_EQ(out_tex->kind, mediaflow::hal::TextureKind::native_texture);
  EXPECT_EQ(out_tex->width, std::uint32_t{1280});
  EXPECT_EQ(out_tex->height, std::uint32_t{720});

  eval.shutdown();
  vk_renderer.reset_pools();
}
#endif
