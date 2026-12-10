// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <utility>

#include "mediaflow/core/timeline/frame_cursor.hpp"
#include "mediaflow/core/timeline/frame_table.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::FrameCursor;
using mediaflow::core::FrameIndex;
using mediaflow::core::FrameLookup;
using mediaflow::core::FrameSelect;
using std::chrono::milliseconds;

}  // namespace

TEST(FrameCursor, StreamingForwardNeedsMoreFrames) {
  FrameCursor cursor;
  EXPECT_EQ(cursor.select(milliseconds(0)).status, FrameSelect::needs_decode);

  cursor.push(milliseconds(0), milliseconds(33));
  EXPECT_EQ(cursor.select(milliseconds(0)).status, FrameSelect::hit);
  EXPECT_EQ(cursor.select(milliseconds(10)).status, FrameSelect::hit);
  EXPECT_EQ(cursor.select(milliseconds(33)).status, FrameSelect::needs_decode);

  cursor.push(milliseconds(33), milliseconds(33));
  EXPECT_EQ(cursor.select(milliseconds(33)).status, FrameSelect::hit);
  EXPECT_EQ(cursor.select(milliseconds(66)).status, FrameSelect::needs_decode);
}

TEST(FrameCursor, BackwardTargetNeedsTable) {
  FrameCursor cursor;
  cursor.push(milliseconds(100), milliseconds(10));

  EXPECT_EQ(cursor.select(milliseconds(50)).status, FrameSelect::needs_table);
}

TEST(FrameCursor, ReverseRequiresCoverage) {
  FrameCursor plain;
  plain.push(milliseconds(0), milliseconds(33));
  EXPECT_EQ(plain.select(milliseconds(10), true).status, FrameSelect::needs_table);

  auto created = FrameIndex::from_entries({{milliseconds(0), milliseconds(33)}}, true);
  ASSERT_TRUE(created.has_value());
  FrameIndex index = std::move(created.value());
  FrameCursor indexed(&index);

  const auto result = indexed.select(milliseconds(10), true);
  EXPECT_EQ(result.status, FrameSelect::hit);
  EXPECT_EQ(result.index, static_cast<std::size_t>(0));

  // 索引完整时，表尾之后的时刻判定为无帧，而不是 needs_table。
  EXPECT_EQ(indexed.select(milliseconds(100), true).status, FrameSelect::absent);
}

TEST(FrameCursor, RecordsDecodedFramesIntoIndex) {
  FrameIndex index;
  FrameCursor cursor(&index);

  cursor.push(milliseconds(0), milliseconds(0));
  cursor.push(milliseconds(33), milliseconds(0));

  ASSERT_EQ(index.entries().size(), static_cast<std::size_t>(2));
  EXPECT_EQ(index.lookup(milliseconds(10)).status, FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(33)).status, FrameLookup::unknown);
  EXPECT_EQ(cursor.select(milliseconds(33)).status, FrameSelect::hit);

  cursor.end_of_stream(milliseconds(33));
  EXPECT_TRUE(index.complete());
  EXPECT_EQ(index.lookup(milliseconds(33)).status, FrameLookup::hit);
  EXPECT_EQ(index.lookup(milliseconds(66)).status, FrameLookup::absent);
}

TEST(FrameCursor, ResetKeepsIndexButClearsCurrentFrame) {
  FrameIndex index;
  FrameCursor cursor(&index);
  cursor.push(milliseconds(0), milliseconds(33));

  cursor.reset();
  EXPECT_FALSE(cursor.has_current());
  // 已录制的索引保留，seek 回来后可直接命中。
  EXPECT_EQ(cursor.select(milliseconds(10)).status, FrameSelect::hit);
}
