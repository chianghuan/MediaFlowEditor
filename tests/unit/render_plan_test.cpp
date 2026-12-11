// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "support/test_framework.hpp"

namespace {

using namespace mediaflow::core;

Timestamp ms(std::int64_t v) { return std::chrono::milliseconds(v); }

Clip make_clip(ClipId id, TrackId track, SourceId src, std::int64_t start_ms,
               std::int64_t dur_ms, std::uint32_t layer = 0, bool is_image = false) {
  Clip c;
  c.id = id;
  c.track = track;
  c.source = src;
  c.layer = layer;
  c.timeline_start = ms(start_ms);
  c.source_in = Timestamp{0};
  c.source_out = ms(dur_ms);
  c.speed = 1.0;
  c.is_image = is_image;
  return c;
}

FrameRef make_tagged_frame(FrameBufferPool& pool, std::uint32_t tag) {
  BufferHandle h = pool.acquire();
  *static_cast<std::uint32_t*>(h.data()) = tag;
  return FrameRef(std::move(h));
}

std::uint32_t read_tag(const FrameRef& frame) {
  if (!frame.valid()) return 0;
  return *static_cast<const std::uint32_t*>(frame.payload());
}

}  // namespace

TEST(RenderPlan, PrunesInactiveTracksCompletely) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 5000, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(3, 2, 103, 10000, 3000)).ok());

  SequenceSpec spec;
  spec.timeline = &tl;

  // t = 1s：只有 Track 0 活跃，Track 1/2 绝不进入 RenderPlan。
  const RenderPlan p1 = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(p1));
  const auto targets1 = extract_decode_targets(p1);
  ASSERT_EQ(targets1.size(), std::size_t{1});
  EXPECT_EQ(targets1[0].clip_id, ClipId{1});
  EXPECT_EQ(targets1[0].source_id, SourceId{101});
  EXPECT_FALSE(targets1[0].is_overlap_transition);

  // t = 4s：空档区间，RenderPlan 为空。
  const RenderPlan p_gap = build_render_plan(spec, ms(4000));
  EXPECT_TRUE(p_gap.empty());
  EXPECT_TRUE(validate_render_plan(p_gap));
}

TEST(RenderPlan, BuildsThreeInputOverlapTransitionWithPerClipColorNorm) {
  Timeline tl;
  // Track 0: Clip 1 [0, 3s) 与 Clip 2 [2s, 5s) 交叠，交叠区间 [2s, 3s)。
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 102, 2000, 3000)).ok());

  SequenceSpec spec;
  spec.timeline = &tl;
  TrackModifierSpec mod;
  mod.transition_mode = "luma_wipe";
  mod.transition_extra_clips.push_back(make_clip(99, 0, 999, 2000, 1000, 0, /*is_image=*/true));
  spec.track_modifiers.emplace(TrackId{0}, std::move(mod));

  const RenderPlan plan = build_render_plan(spec, ms(2400));
  ASSERT_TRUE(validate_render_plan(plan));

  // 查找 TransitionOp：必须有 3 个输入（A, B, Matte），且每个输入都是 ColorNormalizeOp！
  const RenderNode* trans_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<TransitionOp>(n.op)) {
      trans_node = &n;
      break;
    }
  }
  ASSERT_TRUE(trans_node != nullptr);
  ASSERT_EQ(trans_node->inputs.size(), std::size_t{3});
  const auto& trans_op = std::get<TransitionOp>(trans_node->op);
  EXPECT_EQ(trans_op.mode, std::string("luma_wipe"));
  EXPECT_NEAR(trans_op.progress, 0.4, 1e-4);

  for (const PortRef& in : trans_node->inputs) {
    EXPECT_TRUE(std::holds_alternative<ColorNormalizeOp>(plan.nodes[in.node].op));
  }

  // Dry-Run 依赖提取应精准找到 Clip 1 和 Clip 2，且均标记 is_overlap_transition = true。
  const auto targets = extract_decode_targets(plan);
  ASSERT_EQ(targets.size(), std::size_t{2});
  EXPECT_TRUE(targets[0].is_overlap_transition);
  EXPECT_TRUE(targets[1].is_overlap_transition);
}

TEST(RenderPlan, AdjustmentLayerGradesBelowAndLeavesAboveUntouched) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(3, 2, 0, 0, 5000, 2)).ok());    // Track 2: 调节层
  ASSERT_TRUE(tl.add_clip(make_clip(4, 3, 104, 0, 5000, 3)).ok());  // Track 3: 上层字幕

  SequenceSpec spec;
  spec.timeline = &tl;
  TrackModifierSpec adj;
  adj.is_adjustment_layer = true;
  adj.adjustment_effects.push_back(ClipEffectSpec{"lut_grade", 77, 1, 0.8});
  spec.track_modifiers.emplace(TrackId{2}, std::move(adj));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  // 应生成 2 个 CompositorOp（下方收口合图 + 最终合图）以及 1 个夹在中间的 lut_grade EffectOp。
  int compositor_count = 0;
  const RenderNode* lut_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<CompositorOp>(n.op)) ++compositor_count;
    if (const auto* fx = std::get_if<EffectOp>(&n.op); fx != nullptr && fx->kind == "lut_grade") {
      lut_node = &n;
    }
  }
  EXPECT_EQ(compositor_count, 2);
  ASSERT_TRUE(lut_node != nullptr);
  ASSERT_EQ(lut_node->inputs.size(), std::size_t{1});
  EXPECT_TRUE(std::holds_alternative<CompositorOp>(plan.nodes[lut_node->inputs[0].node].op));

  // 根 Compositor 应合入「调色后底图」和「Track 3 未调色层」共 2 层。
  const auto& root_comp = std::get<CompositorOp>(plan.nodes[plan.root].op);
  ASSERT_EQ(root_comp.layers.size(), std::size_t{2});
}

TEST(RenderPlan, TrackMatteSharesUpstreamMultiOutletNodeWithoutDuplication) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());

  SequenceSpec spec;
  spec.timeline = &tl;
  // Track 1 (Clip 2) 挂一个双输出 AIKeyer（port 0 = RGB, port 1 = AlphaMask）。
  spec.clip_effects[ClipId{2}].push_back(ClipEffectSpec{"ai_keyer", 88, /*output_count=*/2, 1.0});
  // Track 0 使用 Track 1 的 port 1 作为跨轨遮罩。
  TrackModifierSpec t0_mod;
  t0_mod.matte_source_track = TrackId{1};
  t0_mod.matte_source_port = 1;
  spec.track_modifiers.emplace(TrackId{0}, std::move(t0_mod));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  // Clip 2 只能出现 1 次 ClipDecodeOp（1-to-N 扇出共享同一个 AIKeyer NodeId！）。
  const auto targets = extract_decode_targets(plan);
  ASSERT_EQ(targets.size(), std::size_t{2});

  const RenderNode* mask_node = nullptr;
  const RenderNode* keyer_node = nullptr;
  for (const RenderNode& n : plan.nodes) {
    if (std::holds_alternative<MaskApplyOp>(n.op)) mask_node = &n;
    if (const auto* fx = std::get_if<EffectOp>(&n.op); fx != nullptr && fx->kind == "ai_keyer") {
      keyer_node = &n;
    }
  }
  ASSERT_TRUE(mask_node != nullptr && keyer_node != nullptr);
  ASSERT_EQ(mask_node->inputs.size(), std::size_t{2});
  EXPECT_EQ(mask_node->inputs[1].node, keyer_node->id);
  EXPECT_EQ(mask_node->inputs[1].port, PortIndex{1});

  // 根 Compositor 应同时引用 MaskApply(port 0) 与同一个 AIKeyer(port 0)。
  const RenderNode& root = plan.nodes[plan.root];
  ASSERT_EQ(root.inputs.size(), std::size_t{2});
  EXPECT_EQ(root.inputs[0].node, mask_node->id);
  EXPECT_EQ(root.inputs[1].node, keyer_node->id);
  EXPECT_EQ(root.inputs[1].port, PortIndex{0});
}

TEST(RenderPlan, NestedCompoundClipSpeedWarpAndDryRunExtraction) {
  Timeline sub_tl;
  ASSERT_TRUE(sub_tl.add_clip(make_clip(10, 0, 501, 0, 4000)).ok());
  auto sub_spec = std::make_shared<SequenceSpec>();
  sub_spec->timeline = &sub_tl;

  Timeline main_tl;
  Clip compound;
  compound.id = 100;
  compound.track = 0;
  compound.source = 0;
  compound.timeline_start = ms(2000);
  compound.source_in = Timestamp{0};
  compound.source_out = ms(4000);
  compound.speed = 2.0;  // 2x 变速：主时间线 2s..4s 对应子时间线 0s..4s
  ASSERT_TRUE(main_tl.add_clip(compound).ok());

  SequenceSpec main_spec;
  main_spec.timeline = &main_tl;
  main_spec.compound_clips.emplace(ClipId{100}, sub_spec);

  // Dry-Run 提前 2 秒在主时间线 2.5s 探测：应穿透复合片段自动算出子片段 source_ts = 1.0s！
  const RenderPlan future = build_render_plan(main_spec, ms(2500));
  ASSERT_TRUE(validate_render_plan(future));
  const auto targets = extract_decode_targets(future);
  ASSERT_EQ(targets.size(), std::size_t{1});
  EXPECT_EQ(targets[0].clip_id, ClipId{10});
  EXPECT_EQ(targets[0].source_id, SourceId{501});
  EXPECT_EQ(targets[0].source_ts.count(), ms(1000).count());
}

TEST(RenderPlan, CachedBuilderReusesTopologyWithinValidInterval) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 3000)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 0, 102, 2000, 3000)).ok());

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.version = 1;

  CachedRenderPlanBuilder builder;
  const RenderPlan a = builder.build(spec, ms(2100));
  const RenderPlan b = builder.build(spec, ms(2500));
  const RenderPlan c = builder.build(spec, ms(3200));

  EXPECT_EQ(builder.cache_misses(), std::uint64_t{2});
  EXPECT_EQ(builder.cache_hits(), std::uint64_t{1});

  // 命中缓存时源时间戳与转场进度必须精确更新。
  EXPECT_EQ(extract_decode_targets(a)[0].source_ts.count(), ms(2100).count());
  EXPECT_EQ(extract_decode_targets(b)[0].source_ts.count(), ms(2500).count());
  EXPECT_EQ(extract_decode_targets(c).size(), std::size_t{1});
}

TEST(FrameGraphExecutor, DeduplicatesConcurrentFanoutAndRoutesMultiOutletPorts) {
  Timeline tl;
  ASSERT_TRUE(tl.add_clip(make_clip(1, 0, 101, 0, 5000, 0)).ok());
  ASSERT_TRUE(tl.add_clip(make_clip(2, 1, 102, 0, 5000, 1)).ok());

  SequenceSpec spec;
  spec.timeline = &tl;
  spec.clip_effects[ClipId{2}].push_back(ClipEffectSpec{"ai_keyer", 88, /*output_count=*/2, 1.0});
  TrackModifierSpec t0_mod;
  t0_mod.matte_source_track = TrackId{1};
  t0_mod.matte_source_port = 1;
  spec.track_modifiers.emplace(TrackId{0}, std::move(t0_mod));

  const RenderPlan plan = build_render_plan(spec, ms(1000));
  ASSERT_TRUE(validate_render_plan(plan));

  ThreadPoolExecutor pool(4, "fg-test");
  SerialExecutor gpu_exec(pool);
  FrameBufferPool frame_pool(byte_buffer_traits(sizeof(std::uint32_t)), 16);

  class MultiOutletTestEvaluator final : public IRenderNodeEvaluator {
   public:
    MultiOutletTestEvaluator(Executor& decode_exec, Executor& gpu_exec, FrameBufferPool& pool)
        : decode_exec_(decode_exec), gpu_exec_(gpu_exec), pool_(pool) {}

    Executor& executor_for(const RenderNode& node) noexcept override {
      if (std::holds_alternative<ClipDecodeOp>(node.op)) {
        return decode_exec_;
      }
      return gpu_exec_;
    }

    Task<NodeOutputs> evaluate(const RenderNode& node, const std::vector<EvaluatedInput>& inputs,
                               const VideoToken&) override {
      {
        std::lock_guard<std::mutex> lock(mu_);
        ++eval_counts_[node.id];
      }
      if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
        // 刻意拉长一点耗时，放大两个分支并发拉取同一 AIKeyer 的竞态窗口。
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        co_return NodeOutputs::single(
            make_tagged_frame(pool_, static_cast<std::uint32_t>(dec->source_id)));
      }
      if (std::holds_alternative<ColorNormalizeOp>(node.op)) {
        co_return NodeOutputs::single(make_tagged_frame(pool_, read_tag(inputs[0].frame) + 1000U));
      }
      if (const auto* fx = std::get_if<EffectOp>(&node.op); fx != nullptr && fx->kind == "ai_keyer") {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // port 0 = RGB(5000), port 1 = AlphaMask(9000)
        std::vector<FrameRef> ports;
        ports.push_back(make_tagged_frame(pool_, 5000U));
        ports.push_back(make_tagged_frame(pool_, 9000U));
        co_return NodeOutputs::multi(std::move(ports));
      }
      if (std::holds_alternative<MaskApplyOp>(node.op)) {
        // 验证输入 1 收到的一定是 port 1 (9000)，而非 port 0 (5000)！
        const std::uint32_t base = read_tag(inputs[0].frame);
        const std::uint32_t mask = read_tag(inputs[1].frame);
        co_return NodeOutputs::single(make_tagged_frame(pool_, base + mask));
      }
      if (std::holds_alternative<CompositorOp>(node.op)) {
        // 验证输入 0 = MaskApply(1101 + 9000 = 10101)，输入 1 = AIKeyer port 0 (5000)！
        const std::uint32_t sum = read_tag(inputs[0].frame) + read_tag(inputs[1].frame);
        co_return NodeOutputs::single(make_tagged_frame(pool_, sum));
      }
      co_return NodeOutputs::failed();
    }

    int count(NodeId id) const {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = eval_counts_.find(id);
      return it == eval_counts_.end() ? 0 : it->second;
    }

   private:
    Executor& decode_exec_;
    Executor& gpu_exec_;
    FrameBufferPool& pool_;
    mutable std::mutex mu_;
    std::unordered_map<NodeId, int> eval_counts_;
  };

  MultiOutletTestEvaluator evaluator(pool, gpu_exec, frame_pool);
  VideoToken token;
  token.timeline_ts = ms(1000);
  const VideoResult res = sync_wait(execute_render_plan(plan, token, evaluator, gpu_exec));

  ASSERT_EQ(res.status, StageStatus::ok);
  // 1101 (Clip1+Color) + 9000 (AIKeyer port 1) + 5000 (AIKeyer port 0) = 15101
  EXPECT_EQ(read_tag(res.frame), std::uint32_t{15101});

  // 全图每一个节点（尤其是被 1-to-N 并发扇出的 AIKeyer 与 Clip 2）必须严格只执行 1 次！
  for (const RenderNode& n : plan.nodes) {
    EXPECT_EQ(evaluator.count(n.id), 1);
  }
}
