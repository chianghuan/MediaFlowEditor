// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/timeline/timeline.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ActiveClip;
using mediaflow::core::Clip;
using mediaflow::core::ClipId;
using mediaflow::core::clip_duration;
using mediaflow::core::clip_end;
using mediaflow::core::ErrorCode;
using mediaflow::core::Timeline;
using mediaflow::core::Timestamp;
using mediaflow::core::TrackId;
using mediaflow::core::TrackQuery;
using mediaflow::core::unwarp;
using mediaflow::core::warp;
using std::chrono::milliseconds;
using std::chrono::seconds;

Clip make_clip(ClipId id, TrackId track, Timestamp start, Timestamp source_in, Timestamp source_out,
               double speed = 1.0, bool reversed = false) {
  Clip clip;
  clip.id = id;
  clip.track = track;
  clip.timeline_start = start;
  clip.source_in = source_in;
  clip.source_out = source_out;
  clip.speed = speed;
  clip.reversed = reversed;
  return clip;
}

}  // namespace

TEST(TimelineMapping, WarpAppliesTrimAndSpeed) {
  const Clip clip = make_clip(1, 0, seconds(1), seconds(10), seconds(14), 2.0);

  EXPECT_EQ(clip_duration(clip), seconds(2));
  EXPECT_EQ(clip_end(clip), seconds(3));
  EXPECT_EQ(warp(clip, seconds(1)), seconds(10));
  EXPECT_EQ(warp(clip, seconds(2)), seconds(12));
  EXPECT_EQ(warp(clip, seconds(3)), seconds(14));  // 终点含在映射内，用于区间端点
  EXPECT_EQ(unwarp(clip, seconds(12)), seconds(2));
}

TEST(TimelineMapping, WarpHandlesReverse) {
  const Clip clip = make_clip(1, 0, seconds(1), seconds(14), seconds(10), 2.0, true);

  EXPECT_EQ(clip_duration(clip), seconds(2));
  EXPECT_EQ(warp(clip, seconds(1)), seconds(14));
  EXPECT_EQ(warp(clip, seconds(2)), seconds(12));
  EXPECT_EQ(warp(clip, seconds(3)), seconds(10));
  EXPECT_EQ(unwarp(clip, seconds(12)), seconds(2));
}

TEST(TimelineMapping, WarpRoundTripReturnsOriginalTime) {
  for (const double speed : {0.5, 1.0, 2.0}) {
    for (const bool reversed : {false, true}) {
      const Clip clip = reversed ? make_clip(1, 0, seconds(2), seconds(9), seconds(5), speed, true)
                                 : make_clip(1, 0, seconds(2), seconds(5), seconds(9), speed);
      const Timestamp samples[] = {Timestamp{seconds(2)},
                                   Timestamp{seconds(2)} + milliseconds(500),
                                   Timestamp{seconds(3)}};
      for (const Timestamp t : samples) {
        EXPECT_EQ(unwarp(clip, warp(clip, t)), t);
      }
    }
  }
}

TEST(TimelineQuery, AdjacentClipsDoNotOverlapAtBoundary) {
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 1, seconds(0), seconds(0), seconds(2))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 1, seconds(2), seconds(5), seconds(7))).ok());

  auto at_zero = timeline.query(seconds(0));
  ASSERT_EQ(at_zero.size(), static_cast<std::size_t>(1));
  ASSERT_EQ(at_zero[0].clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(at_zero[0].clips[0].clip->id, static_cast<ClipId>(1));
  EXPECT_EQ(at_zero[0].clips[0].source_ts, seconds(0));

  auto before_junction = timeline.query(seconds(2) - std::chrono::nanoseconds(1));
  ASSERT_EQ(before_junction.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(before_junction[0].clips[0].clip->id, static_cast<ClipId>(1));

  // 交界处只有后一个片段活动（下闭开）。
  auto at_junction = timeline.query(seconds(2));
  ASSERT_EQ(at_junction.size(), static_cast<std::size_t>(1));
  ASSERT_EQ(at_junction[0].clips.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(at_junction[0].clips[0].clip->id, static_cast<ClipId>(2));
  EXPECT_EQ(at_junction[0].clips[0].source_ts, seconds(5));

  EXPECT_TRUE(timeline.query(seconds(4)).empty());
}

TEST(TimelineQuery, TransitionOverlapReturnsTwoClips) {
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 2, seconds(0), seconds(0), seconds(3))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 2, seconds(2), seconds(0), seconds(3))).ok());

  auto overlapping = timeline.query(milliseconds(2500));
  ASSERT_EQ(overlapping.size(), static_cast<std::size_t>(1));
  ASSERT_EQ(overlapping[0].clips.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(overlapping[0].clips[0].clip->id, static_cast<ClipId>(1));
  EXPECT_EQ(overlapping[0].clips[1].clip->id, static_cast<ClipId>(2));
  EXPECT_EQ(overlapping[0].clips[0].source_ts, milliseconds(2500));
  EXPECT_EQ(overlapping[0].clips[1].source_ts, milliseconds(500));

  // 转场起点同时是 B 的起点：两个片段都活动。
  auto at_start = timeline.query(seconds(2));
  ASSERT_EQ(at_start[0].clips.size(), static_cast<std::size_t>(2));
}

TEST(TimelineQuery, TracksOrderedByIdAndEmptyTracksOmitted) {
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 3, seconds(0), seconds(0), seconds(1))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 1, seconds(0), seconds(0), seconds(1))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(3, 5, seconds(10), seconds(0), seconds(1))).ok());

  auto active = timeline.query(seconds(0));
  ASSERT_EQ(active.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(active[0].track, static_cast<TrackId>(1));
  EXPECT_EQ(active[1].track, static_cast<TrackId>(3));

  const TrackQuery unknown = timeline.query_track(99, seconds(0));
  EXPECT_EQ(unknown.track, static_cast<TrackId>(99));
  EXPECT_TRUE(unknown.clips.empty());
}

TEST(TimelineQuery, DurationIsMaxClipEnd) {
  Timeline timeline;
  EXPECT_EQ(timeline.duration(), Timestamp{0});
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 1, seconds(0), seconds(0), seconds(2))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 2, seconds(5), seconds(0), seconds(4))).ok());
  EXPECT_EQ(timeline.duration(), seconds(9));
}

TEST(TimelineQuery, RejectsInvalidClips) {
  Timeline timeline;

  Clip zero_speed = make_clip(1, 1, seconds(0), seconds(0), seconds(1), 0.0);
  EXPECT_EQ(timeline.add_clip(zero_speed).error(), ErrorCode::invalid_argument);

  Clip empty_trim = make_clip(1, 1, seconds(0), seconds(1), seconds(1));
  EXPECT_EQ(timeline.add_clip(empty_trim).error(), ErrorCode::invalid_argument);

  Clip forward_but_descending = make_clip(1, 1, seconds(0), seconds(2), seconds(1));
  EXPECT_EQ(timeline.add_clip(forward_but_descending).error(), ErrorCode::invalid_argument);

  Clip reversed_but_ascending = make_clip(1, 1, seconds(0), seconds(1), seconds(2), 1.0, true);
  EXPECT_EQ(timeline.add_clip(reversed_but_ascending).error(), ErrorCode::invalid_argument);

  Clip negative_start =
      make_clip(1, 1, seconds(-1), seconds(0), seconds(1));
  EXPECT_EQ(timeline.add_clip(negative_start).error(), ErrorCode::invalid_argument);

  EXPECT_TRUE(timeline.clips().empty());
}

TEST(TimelineQuery, ClipRequestsCarryPerTrackSourceTimeAndSkipEmptyTracks) {
  Timeline timeline;
  ASSERT_TRUE(timeline.add_clip(make_clip(1, 1, seconds(0), seconds(10), seconds(14))).ok());
  // 轨道 2 在 2s 才开始，轨道 3 只有 5s 之后才有内容。
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 2, seconds(2), seconds(20), seconds(25))).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(3, 3, seconds(5), seconds(30), seconds(33))).ok());

  const auto early = mediaflow::core::resolve_clip_requests(timeline, seconds(1));
  ASSERT_EQ(early.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(early[0].track, static_cast<TrackId>(1));
  EXPECT_EQ(early[0].clip_id, static_cast<ClipId>(1));
  EXPECT_EQ(early[0].source_ts, seconds(11));
  EXPECT_EQ(early[0].source_in, seconds(10));
  EXPECT_EQ(early[0].source_out, seconds(14));

  const auto mid = mediaflow::core::resolve_clip_requests(timeline, seconds(3));
  ASSERT_EQ(mid.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(mid[0].track, static_cast<TrackId>(1));
  EXPECT_EQ(mid[0].source_ts, seconds(13));
  EXPECT_EQ(mid[1].track, static_cast<TrackId>(2));
  EXPECT_EQ(mid[1].source_ts, seconds(21));

  // 所有片段都结束后：没有任何轨道有片段，token 不会携带素材请求。
  const auto ended = mediaflow::core::resolve_clip_requests(timeline, seconds(8));
  EXPECT_TRUE(ended.empty());
}

TEST(TimelineQuery, OfflineClipsKeepDurationButProduceNoRequests) {
  Timeline timeline;
  Clip offline = make_clip(1, 1, seconds(0), seconds(10), seconds(14));
  offline.offline = true;
  ASSERT_TRUE(timeline.add_clip(offline).ok());
  ASSERT_TRUE(timeline.add_clip(make_clip(2, 2, seconds(2), seconds(20), seconds(24))).ok());

  // 离线片段仍占据时间线区间，总时长不受影响。
  EXPECT_EQ(timeline.duration(), seconds(6));

  // 离线片段不产生素材请求，其它轨道照常解析。
  const auto offline_window = mediaflow::core::resolve_clip_requests(timeline, seconds(1));
  EXPECT_TRUE(offline_window.empty());
  const auto overlap = mediaflow::core::resolve_clip_requests(timeline, seconds(3));
  ASSERT_EQ(overlap.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(overlap[0].track, static_cast<TrackId>(2));
}

TEST(TimelineQuery, ClipRequestsKeepReverseDirection) {
  Timeline timeline;
  ASSERT_TRUE(
      timeline.add_clip(make_clip(1, 1, seconds(0), seconds(14), seconds(10), 1.0, true)).ok());

  const auto requests = mediaflow::core::resolve_clip_requests(timeline, seconds(1));
  ASSERT_EQ(requests.size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(requests[0].reversed);
  EXPECT_EQ(requests[0].source_ts, seconds(13));
  EXPECT_EQ(requests[0].source_out, seconds(10));
}
