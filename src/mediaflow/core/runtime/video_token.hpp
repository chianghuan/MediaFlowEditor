// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <algorithm>
#include <chrono>
#include <vector>

#include "mediaflow/core/runtime/request.hpp"

namespace mediaflow::core {

// 一个 VideoToken 对应时间线上某一时刻的最多一帧输出。
struct VideoToken {
  TokenContext context;
  std::chrono::nanoseconds timeline_ts{0};
  std::vector<TrackId> active_tracks;
  bool clip_plan = false;
  std::vector<ClipRequest> clips;
  ScrubHint scrub;
  // 极速关键帧模式：解码阶段仅解目标前最近 1 个关键帧即返回（跳过 P/B 帧），供快速缩略图/网格拼图使用。
  bool keyframe_only = false;

  bool cancelled() const noexcept { return context.cancelled(); }
  bool stale() const noexcept { return context.stale(); }

  // 播放态严重迟到判定：供色转/上传/合成等后半段 Stage 在解码之后早停跳过，
  // 保留解码参考链不断，同时省下重算力并尽快释放槽位。
  bool expired_for_playback() const noexcept {
    if (context.immediate_present || context.output_kind != OutputKind::playback ||
        context.clock == nullptr || context.late_drop_threshold.count() <= 0) {
      return false;
    }
    const MediaClockSnapshot snap = context.clock->snapshot();
    if (!snap.running || snap.epoch != context.epoch) {
      return false;
    }
    return (snap.playhead - timeline_ts) > context.late_drop_threshold;
  }
};

inline bool track_is_active(const VideoToken& token, TrackId track) noexcept {
  if (token.clip_plan) {
    return std::find(token.active_tracks.begin(), token.active_tracks.end(), track) !=
           token.active_tracks.end();
  }
  if (token.active_tracks.empty()) {
    return true;
  }
  return std::find(token.active_tracks.begin(), token.active_tracks.end(), track) !=
         token.active_tracks.end();
}

}  // namespace mediaflow::core
