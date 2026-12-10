// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/scrub_planner.hpp"

#include <algorithm>

namespace mediaflow::pipeline {

using core::SeekAccuracy;

namespace {

constexpr std::chrono::nanoseconds kOneNanosecond{1};

std::chrono::nanoseconds positive_frame_duration(std::chrono::nanoseconds duration) noexcept {
  return duration > std::chrono::nanoseconds::zero() ? duration : kOneNanosecond;
}

}  // namespace

ScrubPlanner::ScrubPlanner(ScrubDecodeConfig config) : config_(config) {
  config_.frame_duration = positive_frame_duration(config_.frame_duration);
  config_.max_forward_frames = std::max<std::size_t>(config_.max_forward_frames, 1);
  config_.max_decode_frames = std::max<std::size_t>(config_.max_decode_frames, 1);
}

std::size_t ScrubPlanner::frames_to_cover(std::chrono::nanoseconds span) const noexcept {
  if (span <= std::chrono::nanoseconds::zero()) {
    return 1;
  }
  const std::chrono::nanoseconds interval = config_.frame_duration;
  // 向上取整，并额外加一帧覆盖落在目标上的那一帧。
  const std::int64_t frames = (span + interval - kOneNanosecond) / interval + 1;
  const std::size_t count = static_cast<std::size_t>(frames);
  return std::max<std::size_t>(count, 1);
}

ScrubPlan ScrubPlanner::plan(const VideoToken& token, std::chrono::nanoseconds target,
                             const KeyframeIndex& index) const {
  ScrubPlan result;
  result.target = target;

  // 精度要求关键帧，或方向为后退时，顺序续解没有意义。
  const bool force_jump = token.scrub.accuracy == SeekAccuracy::keyframe ||
                          token.scrub.direction < 0;

  if (!force_jump && position_.has_value() && target >= *position_) {
    const std::chrono::nanoseconds forward = target - *position_;
    const std::chrono::nanoseconds forward_limit =
        config_.frame_duration * static_cast<std::int64_t>(config_.max_forward_frames);
    // 同一 GOP 内续解总是比 seek 便宜：seek 也必须从同一个关键帧解起，
    // 而当前位置已经在关键帧之后，续解只多出「当前位置 → 目标」的帧。
    // 因此同 GOP 不受 max_forward_frames 约束；跨 GOP 或索引缺失时退回距离判据。
    const std::optional<Keyframe> current_keyframe = index.at_or_before(*position_);
    const std::optional<Keyframe> target_keyframe = index.at_or_before(target);
    const bool same_gop = current_keyframe.has_value() && target_keyframe.has_value() &&
                          current_keyframe->pts == target_keyframe->pts;
    if (same_gop || forward <= forward_limit) {
      result.mode = ScrubSeekMode::sequential;
      result.flush = false;
      result.start_pts = *position_;
      result.frame_budget =
          std::min(frames_to_cover(forward), config_.max_decode_frames);
      return result;
    }
  }

  result.mode = ScrubSeekMode::keyframe;
  result.flush = true;

  const std::optional<Keyframe> keyframe = index.at_or_before(target);
  if (keyframe.has_value()) {
    result.start_pts = keyframe->pts;
  } else if (!index.empty()) {
    // 目标早于首个关键帧：只能从首个关键帧向后解，落点会越过目标。
    result.start_pts = index.entries().front().pts;
    result.accuracy_degraded = true;
  } else {
    // 无索引（流式 / 直播）：起点交给调用方，精度无法保证。
    result.start_pts = target;
    result.accuracy_degraded = true;
  }

  if (token.scrub.accuracy == SeekAccuracy::keyframe) {
    // flush 后解出的第一帧就是本次落点，不再向前解。
    result.frame_budget = 1;
  } else {
    result.frame_budget = std::min(frames_to_cover(target - result.start_pts),
                                   config_.max_decode_frames);
  }
  return result;
}

ScrubVerdict ScrubPlanner::on_frame(const VideoToken& token, const ScrubPlan& plan,
                                    std::chrono::nanoseconds decoded_pts,
                                    std::size_t decoded_frames) const noexcept {
  // 硬取消优先于一切已解出的结果：settle / 停止 / 驱逐不得输出。
  if (token.cancelled()) {
    return ScrubVerdict::cancelled;
  }
  // 软过期：目标已被更新的请求取代，停止向旧目标解码并交回当前帧。
  if (token.stale()) {
    return ScrubVerdict::stop_and_return;
  }
  // 关键帧精度只要求目标前最近的关键帧：flush 后第一帧即落点。
  // 不能用 plan.mode 判断——后退同样要 flush，但 exact 精度仍需前向解到目标。
  if (token.scrub.accuracy == SeekAccuracy::keyframe) {
    return ScrubVerdict::stop_and_return;
  }
  if (decoded_pts >= plan.target) {
    // 落点取 at_or_before：越过目标时返回上一帧，避免落点偏后一帧（后退时尤其明显）。
    // 首帧就越界只可能是起点已越过目标（目标早于首帧 / 索引缺失），没有可回退的帧。
    if (decoded_pts > plan.target && !(plan.flush && decoded_frames <= 1)) {
      return ScrubVerdict::stop_and_return_previous;
    }
    return ScrubVerdict::stop_and_return;
  }
  if (decoded_frames >= plan.frame_budget) {
    // 预算用尽仍未命中：与命中目标区分，调用方需标记精度降级。
    return ScrubVerdict::budget_exhausted;
  }
  return ScrubVerdict::keep_decoding;
}

void ScrubPlanner::mark_decoded(std::chrono::nanoseconds pts) noexcept { position_ = pts; }

void ScrubPlanner::reset() noexcept { position_.reset(); }

}  // namespace mediaflow::pipeline
