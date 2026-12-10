// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mediaflow/core/runtime/keyframe_index.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::Keyframe;
using mediaflow::core::KeyframeIndex;
using mediaflow::core::SeekAccuracy;
using mediaflow::core::VideoToken;

constexpr std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

}  // namespace

TEST(KeyframeIndex, EmptyIndexReturnsNoKeyframe) {
  KeyframeIndex index;

  EXPECT_TRUE(index.empty());
  EXPECT_EQ(index.size(), static_cast<std::size_t>(0));
  EXPECT_FALSE(index.at_or_before(ms(0)).has_value());
  EXPECT_FALSE(index.first_after(ms(0)).has_value());
  EXPECT_FALSE(index.nearest(ms(0)).has_value());
}

TEST(KeyframeIndex, AtOrBeforeNeverOvershootsTarget) {
  KeyframeIndex index;
  index.assign({{ms(0), 1}, {ms(10), 2}, {ms(20), 3}, {ms(30), 4}});

  EXPECT_FALSE(index.at_or_before(ms(-1)).has_value());

  EXPECT_EQ(index.at_or_before(ms(0))->byte_offset, std::uint64_t{1});
  EXPECT_EQ(index.at_or_before(ms(0))->pts, ms(0));
  EXPECT_EQ(index.at_or_before(ms(15))->byte_offset, std::uint64_t{2});
  EXPECT_EQ(index.at_or_before(ms(15))->pts, ms(10));
  EXPECT_EQ(index.at_or_before(ms(20))->pts, ms(20));
  EXPECT_EQ(index.at_or_before(ms(31))->pts, ms(30));
}

TEST(KeyframeIndex, FirstAfterReturnsNextKeyframe) {
  KeyframeIndex index;
  index.assign({{ms(0), 0}, {ms(10), 0}, {ms(20), 0}});

  EXPECT_EQ(index.first_after(ms(-1))->pts, ms(0));
  EXPECT_EQ(index.first_after(ms(0))->pts, ms(10));
  EXPECT_EQ(index.first_after(ms(10))->pts, ms(20));
  EXPECT_FALSE(index.first_after(ms(20)).has_value());
  EXPECT_FALSE(index.first_after(ms(30)).has_value());
}

TEST(KeyframeIndex, NearestTieChoosesEarlierKeyframe) {
  KeyframeIndex index;
  index.assign({{ms(0), 0}, {ms(10), 1}});

  EXPECT_EQ(index.nearest(ms(5))->pts, ms(0));
  EXPECT_EQ(index.nearest(ms(4))->pts, ms(0));
  EXPECT_EQ(index.nearest(ms(6))->pts, ms(10));
  EXPECT_EQ(index.nearest(ms(-5))->pts, ms(0));
  EXPECT_EQ(index.nearest(ms(15))->pts, ms(10));
}

TEST(KeyframeIndex, AssignSortsAndDeduplicatesKeepingFirstEntry) {
  KeyframeIndex index;
  index.assign({{ms(20), 3}, {ms(0), 1}, {ms(10), 2}, {ms(10), 9}, {ms(0), 8}});

  ASSERT_EQ(index.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(index.entries()[0].pts, ms(0));
  EXPECT_EQ(index.entries()[0].byte_offset, std::uint64_t{1});
  EXPECT_EQ(index.entries()[1].pts, ms(10));
  EXPECT_EQ(index.entries()[1].byte_offset, std::uint64_t{2});
  EXPECT_EQ(index.entries()[2].pts, ms(20));
  EXPECT_EQ(index.entries()[2].byte_offset, std::uint64_t{3});
}

TEST(KeyframeIndex, AddRequiresStrictlyIncreasingPts) {
  KeyframeIndex index;

  EXPECT_TRUE(index.add({ms(10), 1}));
  EXPECT_FALSE(index.add({ms(10), 2}));
  EXPECT_FALSE(index.add({ms(5), 3}));
  EXPECT_EQ(index.size(), static_cast<std::size_t>(1));

  EXPECT_TRUE(index.add({ms(20), 4}));
  ASSERT_EQ(index.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(index.entries()[1].pts, ms(20));
}

TEST(KeyframeIndex, ClearRemovesAllEntries) {
  KeyframeIndex index;
  index.assign({{ms(0), 0}, {ms(10), 1}});
  ASSERT_EQ(index.size(), static_cast<std::size_t>(2));

  index.clear();
  EXPECT_TRUE(index.empty());
  EXPECT_FALSE(index.at_or_before(ms(10)).has_value());
}

TEST(KeyframeIndex, LookupScalesToDenseIndex) {
  KeyframeIndex index;
  for (int i = 0; i < 100; ++i) {
    EXPECT_TRUE(index.add({ms(i * 10), static_cast<std::uint64_t>(i)}));
  }

  EXPECT_EQ(index.at_or_before(ms(55))->pts, ms(50));
  EXPECT_EQ(index.at_or_before(ms(50))->pts, ms(50));
  EXPECT_EQ(index.first_after(ms(55))->pts, ms(60));
  EXPECT_EQ(index.nearest(ms(54))->pts, ms(50));
  EXPECT_EQ(index.nearest(ms(56))->pts, ms(60));
}

TEST(ScrubHint, DefaultsDescribeExactPlaybackRequest) {
  VideoToken token;

  EXPECT_FALSE(token.scrub.active);
  EXPECT_EQ(token.scrub.accuracy, SeekAccuracy::exact);
  EXPECT_EQ(token.scrub.direction, std::int64_t{1});
  EXPECT_EQ(token.scrub.tolerance, std::chrono::milliseconds{1});
  EXPECT_EQ(token.scrub.effective_tolerance(), std::chrono::milliseconds{1});
}

TEST(ScrubHint, ToleranceHasOneMillisecondFloor) {
  VideoToken token;
  // 低于下限的取值（含 0 与负数）按 1ms 处理，避免零窗口把落点全部拒掉。
  token.scrub.tolerance = std::chrono::nanoseconds::zero();
  EXPECT_EQ(token.scrub.effective_tolerance(), std::chrono::milliseconds{1});

  token.scrub.tolerance = std::chrono::nanoseconds{-5};
  EXPECT_EQ(token.scrub.effective_tolerance(), std::chrono::milliseconds{1});

  // 高于下限的取值原样保留：tolerance 是前后对称半径。
  token.scrub.tolerance = ms(5);
  EXPECT_EQ(token.scrub.effective_tolerance(), ms(5));
}

TEST(ScrubHint, PropagatesOnTokenCopy) {
  VideoToken token;
  token.scrub.active = true;
  token.scrub.accuracy = SeekAccuracy::keyframe;
  token.scrub.direction = -1;
  token.scrub.tolerance = ms(16);

  VideoToken copy = token;
  EXPECT_TRUE(copy.scrub.active);
  EXPECT_EQ(copy.scrub.accuracy, SeekAccuracy::keyframe);
  EXPECT_EQ(copy.scrub.direction, std::int64_t{-1});
  EXPECT_EQ(copy.scrub.tolerance, ms(16));
}
