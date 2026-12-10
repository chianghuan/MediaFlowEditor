// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/keyframe_index.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/pipeline/scrub_planner.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::EpochSource;
using mediaflow::core::KeyframeIndex;
using mediaflow::core::TokenAdmission;
using mediaflow::core::VideoToken;
using mediaflow::pipeline::ScrubDecodeConfig;
using mediaflow::pipeline::ScrubPlan;
using mediaflow::pipeline::ScrubPlanner;
using mediaflow::pipeline::ScrubSeekMode;
using mediaflow::pipeline::ScrubVerdict;

constexpr std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

// 10ms 帧间隔让帧预算的算术保持整数，便于断言精确值。
ScrubDecodeConfig test_config() {
  ScrubDecodeConfig config;
  config.frame_duration = ms(10);
  config.max_forward_frames = 12;  // 顺序续解上限 120ms
  config.max_decode_frames = 120;
  return config;
}

KeyframeIndex make_index() {
  KeyframeIndex index;
  index.assign({{ms(0), 0}, {ms(500), 1}, {ms(1000), 2}});
  return index;
}

}  // namespace

TEST(ScrubPlanner, SlowForwardReusesCurrentPosition) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(0));
  KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(50), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_FALSE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(0));
  EXPECT_EQ(plan.target, ms(50));
  // 50ms / 10ms = 5 帧，再加一帧覆盖落在目标上的那一帧。
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(6));
  EXPECT_FALSE(plan.accuracy_degraded);
}

TEST(ScrubPlanner, DistantForwardJumpsToKeyframe) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(0));
  KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(900), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(500));  // 目标前最近的关键帧
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(41));  // 400ms / 10ms + 1
}

TEST(ScrubPlanner, BackwardDirectionAlwaysJumps) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(1000));
  KeyframeIndex index = make_index();

  VideoToken token;
  token.scrub.direction = -1;
  const ScrubPlan plan = planner.plan(token, ms(950), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(500));
}

TEST(ScrubPlanner, BackwardExactKeepsDecodingToTarget) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(1000));
  const KeyframeIndex index = make_index();

  VideoToken token;
  token.scrub.direction = -1;
  const ScrubPlan plan = planner.plan(token, ms(950), index);

  // 后退只是跳转手段，exact 精度仍要前向解到 950ms，不能在关键帧 500ms 处收尾。
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(46));  // 450ms / 10ms + 1
  EXPECT_FALSE(plan.accuracy_degraded);
  EXPECT_EQ(planner.on_frame(token, plan, ms(500), 1), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(940), 45), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(950), 46), ScrubVerdict::stop_and_return);
}

TEST(ScrubPlanner, ExactLandingReturnsPreviousFrameWhenOvershooting) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(1000));
  const KeyframeIndex index = make_index();

  VideoToken token;
  token.scrub.direction = -1;
  const ScrubPlan plan = planner.plan(token, ms(955), index);

  // 帧序列为 10ms 对齐，955ms 落在 950 与 960 之间：落到帧上取 950。
  EXPECT_EQ(planner.on_frame(token, plan, ms(950), 46), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(960), 47),
            ScrubVerdict::stop_and_return_previous);
}

TEST(ScrubPlanner, DegradedStartPastTargetReturnsCurrentFrame) {
  ScrubPlanner planner(test_config());
  KeyframeIndex index;
  index.assign({{ms(200), 0}});

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(100), index);

  EXPECT_TRUE(plan.accuracy_degraded);
  // 起点已越过目标，没有可回退的上一帧，只能返回当前帧。
  EXPECT_EQ(planner.on_frame(token, plan, ms(200), 1), ScrubVerdict::stop_and_return);
}

TEST(ScrubPlanner, SequentialSameTargetReturnsPreviousFrame) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(50));
  const KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(50), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_FALSE(plan.flush);
  // 目标就是当前位置，继续解出的第一帧已经越过目标，应回退到上一帧。
  EXPECT_EQ(planner.on_frame(token, plan, ms(60), 1),
            ScrubVerdict::stop_and_return_previous);
}

TEST(ScrubPlanner, KeyframeAccuracyReturnsFirstDecodedFrame) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(0));
  KeyframeIndex index = make_index();

  VideoToken token;
  token.scrub.accuracy = mediaflow::core::SeekAccuracy::keyframe;
  const ScrubPlan plan = planner.plan(token, ms(50), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(0));
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(1));

  // 关键帧模式不向前解：第一帧即落点。
  EXPECT_EQ(planner.on_frame(token, plan, ms(0), 1), ScrubVerdict::stop_and_return);
}

TEST(ScrubPlanner, ExactDecodingKeepsGoingUntilTarget) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(0));
  const KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(50), index);

  EXPECT_EQ(planner.on_frame(token, plan, ms(10), 1), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(40), 4), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(50), 5), ScrubVerdict::stop_and_return);
  // 越过后收尾并回退到包含目标的上一帧，不继续消耗解码器。
  EXPECT_EQ(planner.on_frame(token, plan, ms(60), 6),
            ScrubVerdict::stop_and_return_previous);
}

TEST(ScrubPlanner, FrameBudgetStopsBeforeTarget) {
  ScrubPlanner planner(test_config());

  ScrubPlan plan;
  plan.mode = ScrubSeekMode::sequential;
  plan.target = ms(1000);
  plan.frame_budget = 3;

  VideoToken token;
  EXPECT_EQ(planner.on_frame(token, plan, ms(10), 1), ScrubVerdict::keep_decoding);
  EXPECT_EQ(planner.on_frame(token, plan, ms(20), 2), ScrubVerdict::keep_decoding);
  // 预算用尽：返回已解出的最后一帧，并用独立 verdict 与命中目标区分。
  EXPECT_EQ(planner.on_frame(token, plan, ms(30), 3), ScrubVerdict::budget_exhausted);
}

TEST(ScrubPlanner, StaleTokenReturnsCurrentFrame) {
  ScrubPlanner planner(test_config());
  EpochSource epochs(5);

  VideoToken token;
  token.context.epoch = 5;
  token.context.cancel = epochs.view();

  ScrubPlan plan;
  plan.mode = ScrubSeekMode::sequential;
  plan.target = ms(1000);
  plan.frame_budget = 10;

  // 拖动中目标被更新：旧 token 软过期，应停止向旧目标解码并交回当前帧。
  epochs.advance();
  EXPECT_TRUE(token.stale());
  EXPECT_FALSE(token.cancelled());
  EXPECT_EQ(planner.on_frame(token, plan, ms(20), 1), ScrubVerdict::stop_and_return);
}

TEST(ScrubPlanner, CancelledTokenReportsCancelled) {
  ScrubPlanner planner(test_config());
  EpochSource epochs(5);
  TokenAdmission admission(4);

  VideoToken token;
  token.context.epoch = 5;
  token.context.cancel = epochs.view();
  epochs.cancel_before(6, admission);

  ScrubPlan plan;
  plan.target = ms(1000);
  plan.frame_budget = 10;

  EXPECT_TRUE(token.cancelled());
  EXPECT_EQ(planner.on_frame(token, plan, ms(20), 1), ScrubVerdict::cancelled);
}

TEST(ScrubPlanner, TargetBeforeFirstKeyframeIsDegraded) {
  ScrubPlanner planner(test_config());
  KeyframeIndex index;
  index.assign({{ms(200), 0}});

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(100), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_EQ(plan.start_pts, ms(200));
  EXPECT_TRUE(plan.accuracy_degraded);
}

TEST(ScrubPlanner, EmptyIndexIsDegradedAndStartsAtTarget) {
  ScrubPlanner planner(test_config());
  const KeyframeIndex index;

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(500), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(500));
  EXPECT_TRUE(plan.accuracy_degraded);
}

TEST(ScrubPlanner, DecodeBudgetIsClamped) {
  ScrubDecodeConfig config;
  config.frame_duration = ms(10);
  config.max_forward_frames = 30;  // 允许顺序续解 300ms
  config.max_decode_frames = 5;    // 但单 token 最多解 5 帧

  ScrubPlanner planner(config);
  planner.mark_decoded(ms(0));
  const KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(100), index);

  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(5));
}

TEST(ScrubPlanner, MarkDecodedEnablesSequentialContinuation) {
  ScrubPlanner planner(test_config());
  const KeyframeIndex index = make_index();

  VideoToken token;
  // 跳关键帧后解码器停在 500ms，下一个邻近目标可以继续顺序解。
  planner.mark_decoded(ms(500));
  EXPECT_EQ(planner.position(), std::optional<std::chrono::nanoseconds>(ms(500)));

  const ScrubPlan plan = planner.plan(token, ms(540), index);
  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_EQ(plan.start_pts, ms(500));
}

TEST(ScrubPlanner, ResetForcesJumpAgain) {
  ScrubPlanner planner(test_config());
  const KeyframeIndex index = make_index();

  planner.mark_decoded(ms(500));
  planner.reset();
  EXPECT_FALSE(planner.position().has_value());

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(540), index);
  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(500));
}

TEST(ScrubPlanner, NonPositiveFrameDurationIsNormalized) {
  ScrubDecodeConfig config;
  config.frame_duration = std::chrono::nanoseconds::zero();
  config.max_forward_frames = 12;
  config.max_decode_frames = 120;

  ScrubPlanner planner(config);
  planner.mark_decoded(ms(0));
  const KeyframeIndex index = make_index();

  // 帧间隔被规范为 1ns 后，跨 GOP 的可见距离会退化为跳关键帧，而不是除零。
  // 同 GOP 不受距离判据约束，因此这里取跨 GOP 的目标（900ms 在 500ms 那个 GOP）。
  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(900), index);
  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(120));  // 400ms / 1ns+1 被上限截断
}

TEST(ScrubPlanner, LongGopForwardStaysSequentialBeyondDistanceLimit) {
  ScrubDecodeConfig config;
  config.frame_duration = ms(10);
  config.max_forward_frames = 5;  // 距离判据只允许 50ms
  config.max_decode_frames = 120;

  ScrubPlanner planner(config);
  planner.mark_decoded(ms(0));

  KeyframeIndex index;  // 长 GOP：下一个关键帧在 5s
  index.assign({{ms(0), 0}, {ms(5000), 1}});

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(300), index);

  // 同 GOP 内 seek 也必须从 0 解起，续解严格更便宜：不受距离上限约束。
  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_FALSE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(0));
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(31));  // 300ms / 10ms + 1
}

TEST(ScrubPlanner, CrossGopShortForwardStillContinues) {
  ScrubPlanner planner(test_config());  // 距离上限 120ms
  planner.mark_decoded(ms(480));
  const KeyframeIndex index = make_index();  // 关键帧 0 / 500 / 1000

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(520), index);

  // 虽然跨过 500ms 的关键帧，但只多解 4 帧，比重置解码器更便宜。
  ASSERT_TRUE(index.at_or_before(ms(480)).has_value());
  ASSERT_TRUE(index.at_or_before(ms(520)).has_value());
  EXPECT_EQ(index.at_or_before(ms(480))->pts, ms(0));
  EXPECT_EQ(index.at_or_before(ms(520))->pts, ms(500));
  EXPECT_EQ(plan.mode, ScrubSeekMode::sequential);
  EXPECT_FALSE(plan.flush);
  EXPECT_EQ(plan.frame_budget, static_cast<std::size_t>(5));  // 40ms / 10ms + 1
}

TEST(ScrubPlanner, CrossGopDistantForwardJumpsToKeyframe) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(480));
  const KeyframeIndex index = make_index();

  VideoToken token;
  const ScrubPlan plan = planner.plan(token, ms(900), index);

  // 跨 GOP 且距离 420ms 超过上限：跳转到目标前最近的关键帧。
  EXPECT_EQ(plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(plan.flush);
  EXPECT_EQ(plan.start_pts, ms(500));
}

TEST(ScrubPlanner, EmptyIndexFallsBackToDistanceRule) {
  ScrubPlanner planner(test_config());
  planner.mark_decoded(ms(1000));
  const KeyframeIndex index;  // 流式/直播：无 GOP 信息

  VideoToken token;
  const ScrubPlan near_plan = planner.plan(token, ms(1050), index);
  EXPECT_EQ(near_plan.mode, ScrubSeekMode::sequential);
  EXPECT_FALSE(near_plan.flush);

  const ScrubPlan far_plan = planner.plan(token, ms(1500), index);
  EXPECT_EQ(far_plan.mode, ScrubSeekMode::keyframe);
  EXPECT_TRUE(far_plan.accuracy_degraded);
}
