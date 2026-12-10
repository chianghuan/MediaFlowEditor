// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/timeline/timeline.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>

namespace mediaflow::core {

namespace {

Timestamp round_to_ns(double value) noexcept {
  return Timestamp{static_cast<std::int64_t>(std::llround(value))};
}

}  // namespace

double source_rate(const Clip& clip) noexcept {
  return clip.reversed ? -clip.speed : clip.speed;
}

Timestamp clip_duration(const Clip& clip) noexcept {
  if (clip.speed <= 0.0) return Timestamp{0};
  const double source_span = std::abs(static_cast<double>((clip.source_out - clip.source_in).count()));
  return round_to_ns(source_span / clip.speed);
}

Timestamp clip_end(const Clip& clip) noexcept {
  return clip.timeline_start + clip_duration(clip);
}

Timestamp warp(const Clip& clip, Timestamp timeline_ts) noexcept {
  const double elapsed = static_cast<double>((timeline_ts - clip.timeline_start).count());
  return clip.source_in + round_to_ns(elapsed * source_rate(clip));
}

Timestamp unwarp(const Clip& clip, Timestamp source_ts) noexcept {
  const double rate = source_rate(clip);
  if (rate == 0.0) return clip.timeline_start;
  const double delta = static_cast<double>((source_ts - clip.source_in).count());
  return clip.timeline_start + round_to_ns(delta / rate);
}

Status Timeline::add_clip(Clip clip) {
  if (clip.speed <= 0.0 || clip.timeline_start.count() < 0) {
    return ErrorCode::invalid_argument;
  }
  if (clip.source_in == clip.source_out) {
    return ErrorCode::invalid_argument;
  }
  // 正向要求 source_out > source_in；倒放要求 source_out < source_in。
  const bool forward = clip.source_out > clip.source_in;
  if (forward == clip.reversed) {
    return ErrorCode::invalid_argument;
  }

  clips_.push_back(clip);
  std::stable_sort(clips_.begin(), clips_.end(), [](const Clip& lhs, const Clip& rhs) {
    if (lhs.timeline_start != rhs.timeline_start) {
      return lhs.timeline_start < rhs.timeline_start;
    }
    return lhs.id < rhs.id;
  });
  return {};
}

Timestamp Timeline::duration() const noexcept {
  Timestamp result{0};
  for (const Clip& clip : clips_) {
    result = std::max(result, clip_end(clip));
  }
  return result;
}

std::vector<TrackQuery> Timeline::query(Timestamp timeline_ts) const {
  std::map<TrackId, TrackQuery> by_track;
  for (const Clip& clip : clips_) {
    if (timeline_ts < clip.timeline_start || timeline_ts >= clip_end(clip)) {
      continue;
    }
    TrackQuery& track_query = by_track[clip.track];
    track_query.track = clip.track;
    track_query.clips.push_back(ActiveClip{&clip, warp(clip, timeline_ts)});
  }

  std::vector<TrackQuery> result;
  result.reserve(by_track.size());
  for (auto& entry : by_track) {
    result.push_back(std::move(entry.second));
  }
  return result;
}

TrackQuery Timeline::query_track(TrackId track, Timestamp timeline_ts) const {
  TrackQuery result;
  result.track = track;
  for (const Clip& clip : clips_) {
    if (clip.track != track) continue;
    // clips_ 按起点全局升序：同轨后续片段起点只会更晚。
    if (timeline_ts < clip.timeline_start) break;
    if (timeline_ts < clip_end(clip)) {
      result.clips.push_back(ActiveClip{&clip, warp(clip, timeline_ts)});
    }
  }
  return result;
}

std::vector<ClipRequest> resolve_clip_requests(const Timeline& timeline, Timestamp timeline_ts) {
  std::vector<ClipRequest> requests;
  for (const TrackQuery& track_query : timeline.query(timeline_ts)) {
    for (const ActiveClip& active : track_query.clips) {
      // 离线片段不产生素材请求：本拍该轨道按「无素材」参与汇合，由输出策略兜底。
      if (active.clip->offline) {
        continue;
      }
      ClipRequest request;
      request.track = active.clip->track;
      request.clip_id = active.clip->id;
      request.source = active.clip->source;
      request.source_ts = active.source_ts;
      request.source_in = active.clip->source_in;
      request.source_out = active.clip->source_out;
      request.speed = active.clip->speed;
      request.reversed = active.clip->reversed;
      request.layer = active.clip->layer;
      requests.push_back(request);
    }
  }
  return requests;
}

}  // namespace mediaflow::core
