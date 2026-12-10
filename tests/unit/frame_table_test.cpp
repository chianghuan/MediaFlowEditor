// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <vector>

#include "mediaflow/core/timeline/frame_table.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::FrameEntry;
using mediaflow::core::kNoFrame;
using mediaflow::core::select_frame;
using std::chrono::milliseconds;

std::vector<FrameEntry> make_table(std::initializer_list<FrameEntry> entries) {
  return std::vector<FrameEntry>(entries);
}

}  // namespace

TEST(FrameTable, ConstantFrameRateBoundaries) {
  const auto frames = make_table({
      {milliseconds(0), milliseconds(33)},
      {milliseconds(33), milliseconds(33)},
  });

  EXPECT_EQ(select_frame(frames, milliseconds(0)), static_cast<std::size_t>(0));
  EXPECT_EQ(select_frame(frames, milliseconds(32)), static_cast<std::size_t>(0));
  // 精确 pts：选中后一帧，不重复选中前一帧。
  EXPECT_EQ(select_frame(frames, milliseconds(33)), static_cast<std::size_t>(1));
  EXPECT_EQ(select_frame(frames, milliseconds(65)), static_cast<std::size_t>(1));
  EXPECT_EQ(select_frame(frames, milliseconds(66)), kNoFrame);
}

TEST(FrameTable, VariableFrameRateGapsReturnNoFrame) {
  const auto frames = make_table({
      {milliseconds(0), milliseconds(10)},
      {milliseconds(10), milliseconds(10)},
      {milliseconds(30), milliseconds(10)},
  });

  EXPECT_EQ(select_frame(frames, milliseconds(19)), static_cast<std::size_t>(1));
  EXPECT_EQ(select_frame(frames, milliseconds(20)), kNoFrame);
  EXPECT_EQ(select_frame(frames, milliseconds(29)), kNoFrame);
  EXPECT_EQ(select_frame(frames, milliseconds(30)), static_cast<std::size_t>(2));
  EXPECT_EQ(select_frame(frames, milliseconds(39)), static_cast<std::size_t>(2));
  EXPECT_EQ(select_frame(frames, milliseconds(40)), kNoFrame);
}

TEST(FrameTable, BeforeFirstFrameAndEmptyTable) {
  const auto frames = make_table({{milliseconds(10), milliseconds(10)}});
  EXPECT_EQ(select_frame(frames, milliseconds(9)), kNoFrame);

  const std::vector<FrameEntry> empty;
  EXPECT_EQ(select_frame(empty, milliseconds(0)), kNoFrame);
}

TEST(FrameTable, ZeroDurationEntryIsNeverSelected) {
  const auto frames = make_table({{milliseconds(0), milliseconds(0)}});
  EXPECT_EQ(select_frame(frames, milliseconds(0)), kNoFrame);
}

TEST(FrameTable, IndexFromEntriesValidates) {
  auto empty = mediaflow::core::FrameIndex::from_entries({}, true);
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty.value().lookup(milliseconds(0)).status, mediaflow::core::FrameLookup::absent);

  EXPECT_FALSE(mediaflow::core::FrameIndex::from_entries(
                   {{milliseconds(0), milliseconds(0)}}, true)
                   .has_value());
  EXPECT_FALSE(mediaflow::core::FrameIndex::from_entries(
                   {{milliseconds(10), milliseconds(5)}, {milliseconds(10), milliseconds(5)}},
                   true)
                   .has_value());
  EXPECT_FALSE(mediaflow::core::FrameIndex::from_entries(
                   {{milliseconds(10), milliseconds(5)}, {milliseconds(0), milliseconds(5)}}, true)
                   .has_value());
}

TEST(FrameTable, IndexLookupTriState) {
  auto created = mediaflow::core::FrameIndex::from_entries(
      {{milliseconds(0), milliseconds(10)}, {milliseconds(10), milliseconds(10)}}, false);
  ASSERT_TRUE(created.has_value());
  mediaflow::core::FrameIndex index = std::move(created.value());

  EXPECT_EQ(index.lookup(milliseconds(5)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(5)).index, static_cast<std::size_t>(0));
  EXPECT_EQ(index.lookup(milliseconds(15)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(15)).index, static_cast<std::size_t>(1));
  // 未完整索引：表尾之后是未录制。
  EXPECT_EQ(index.lookup(milliseconds(20)).status, mediaflow::core::FrameLookup::unknown);

  index.mark_complete();
  EXPECT_EQ(index.lookup(milliseconds(20)).status, mediaflow::core::FrameLookup::absent);
}

TEST(FrameTable, IndexReportsGapsAsAbsent) {
  auto created = mediaflow::core::FrameIndex::from_entries(
      {{milliseconds(0), milliseconds(10)}, {milliseconds(30), milliseconds(10)}}, true);
  ASSERT_TRUE(created.has_value());
  const mediaflow::core::FrameIndex& index = created.value();

  EXPECT_EQ(index.lookup(milliseconds(20)).status, mediaflow::core::FrameLookup::absent);
  EXPECT_EQ(index.lookup(milliseconds(29)).status, mediaflow::core::FrameLookup::absent);
  EXPECT_EQ(index.lookup(milliseconds(30)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(39)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(40)).status, mediaflow::core::FrameLookup::absent);
}

TEST(FrameTable, IndexStreamingAppendResolvesPendingDuration) {
  mediaflow::core::FrameIndex index;
  index.append(milliseconds(0), milliseconds(0));
  // duration 未定前该帧尚未覆盖任何区间。
  EXPECT_EQ(index.lookup(milliseconds(0)).status, mediaflow::core::FrameLookup::unknown);

  index.append(milliseconds(33), milliseconds(0));
  EXPECT_EQ(index.entries()[0].duration, milliseconds(33));
  EXPECT_EQ(index.lookup(milliseconds(10)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(10)).index, static_cast<std::size_t>(0));
  EXPECT_EQ(index.lookup(milliseconds(33)).status, mediaflow::core::FrameLookup::unknown);

  index.mark_complete(milliseconds(33));
  const auto last = index.lookup(milliseconds(33));
  EXPECT_EQ(last.status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(last.index, static_cast<std::size_t>(1));
  EXPECT_EQ(index.lookup(milliseconds(66)).status, mediaflow::core::FrameLookup::absent);
}

TEST(FrameTable, IndexRecordsSeekSegments) {
  mediaflow::core::FrameIndex index;
  index.append(milliseconds(0), milliseconds(10));
  index.append(milliseconds(100), milliseconds(10));

  ASSERT_EQ(index.coverage().size(), static_cast<std::size_t>(2));
  EXPECT_EQ(index.lookup(milliseconds(5)).status, mediaflow::core::FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(50)).status, mediaflow::core::FrameLookup::unknown);
  EXPECT_TRUE(index.covers_span(milliseconds(0), milliseconds(10)));
  EXPECT_FALSE(index.covers_span(milliseconds(0), milliseconds(50)));
}

TEST(FrameTable, IndexIgnoresBackwardFrames) {
  mediaflow::core::FrameIndex index;
  index.append(milliseconds(100), milliseconds(10));
  index.append(milliseconds(50), milliseconds(10));

  ASSERT_EQ(index.entries().size(), static_cast<std::size_t>(1));
  EXPECT_EQ(index.entries()[0].pts, milliseconds(100));
}
