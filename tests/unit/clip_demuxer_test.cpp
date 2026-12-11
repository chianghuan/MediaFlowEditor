// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/pipeline/clip_demuxer.hpp"
#include "mediaflow/pipeline/frame_reorder.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::core::ErrorCode;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::StreamKind;
using mediaflow::pipeline::ClipDemuxer;
using mediaflow::pipeline::DemuxRange;
using mediaflow::pipeline::FrameReorderBuffer;
using mediaflow::pipeline::IEncodedPacketSource;
using mediaflow::pipeline::SourcePacket;
using mediaflow::pipeline::SourceReadContext;

std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

SourcePacket make_packet(std::int64_t pts_ms, bool discontinuity = false) {
  EncodedPacket encoded;
  encoded.pts = ms(pts_ms);
  encoded.dts = encoded.pts;
  encoded.kind = StreamKind::video;
  return SourcePacket{encoded, discontinuity};
}

// 可定位的假源：seek 只移动读取位置，不丢弃已取走的包。
class FakeSource final : public IEncodedPacketSource {
 public:
  std::vector<SourcePacket> packets;
  int seek_calls = 0;
  int flush_calls = 0;
  std::chrono::nanoseconds last_seek{0};

  core::Expected<SourcePacket> next(const SourceReadContext& /*context*/,
                                    StreamKind /*kind*/) override {
    if (index_ >= packets.size()) {
      return ErrorCode::container_eof;
    }
    return packets[index_++];
  }

  core::Status seek(const SourceReadContext& /*context*/,
                    std::chrono::nanoseconds timeline_ts) override {
    ++seek_calls;
    last_seek = timeline_ts;
    index_ = 0;
    while (index_ < packets.size() && packets[index_].packet.pts < timeline_ts) {
      ++index_;
    }
    return {};
  }

  core::Status flush(const SourceReadContext& /*context*/) override {
    ++flush_calls;
    return {};
  }

 private:
  std::size_t index_ = 0;
};

hal::DecodedFrame decoded_at(std::int64_t pts_ms) {
  hal::DecodedFrame frame;
  frame.pts = ms(pts_ms);
  return frame;
}

}  // namespace

TEST(ClipDemuxer, PositionedForResetsLocallyWithoutSeekingSource) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(100), make_packet(200)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});

  // 模拟 barrier：Source 已物理定位到落点，Demux 只登记本代次的定位目标。
  ASSERT_TRUE(source.seek(SourceReadContext{1, 4}, ms(100)).ok());
  const int seeks_after_position = source.seek_calls;
  demux.reset_after_reposition(4, ms(100));

  EXPECT_TRUE(demux.positioned_for(4, ms(100)));
  EXPECT_FALSE(demux.positioned_for(3, ms(100)));
  EXPECT_FALSE(demux.positioned_for(4, ms(0)));

  const auto packet = core::sync_wait(demux.next());
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, ms(100));
  EXPECT_EQ(source.seek_calls, seeks_after_position);

  // 主动 seek 使定位记录失效，之后必须重新定位 reader。
  ASSERT_TRUE(core::sync_wait(demux.seek(ms(0))).ok());
  EXPECT_FALSE(demux.positioned_for(4, ms(100)));
}

TEST(ClipDemuxer, OutputsOnlyConfiguredRange) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(100), make_packet(200), make_packet(300),
                    make_packet(400)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{ms(100), ms(300)}, 4});

  const auto first = core::sync_wait(demux.next());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().packet.pts, ms(100));

  const auto second = core::sync_wait(demux.next());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second.value().packet.pts, ms(200));

  const auto exhausted = core::sync_wait(demux.next());
  ASSERT_FALSE(exhausted.has_value());
  EXPECT_EQ(exhausted.error(), ErrorCode::container_eof);
  EXPECT_TRUE(demux.exhausted());
}

TEST(ClipDemuxer, KeepsReorderedPacketsInsideRangeTail) {
  // 解码顺序 0、100、90、200：90 的呈现时间早于 100，不能被 150 的上界提前截断。
  FakeSource source;
  source.packets = {make_packet(0), make_packet(100), make_packet(90), make_packet(200)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{ms(0), ms(150)}, 2});

  const auto first = core::sync_wait(demux.next());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().packet.pts, ms(0));

  const auto second = core::sync_wait(demux.next());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second.value().packet.pts, ms(100));

  const auto third = core::sync_wait(demux.next());
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third.value().packet.pts, ms(90));

  EXPECT_FALSE(core::sync_wait(demux.next()).has_value());
}

TEST(ClipDemuxer, DiscontinuityClearsLookaheadAndRebuildsSegment) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(10, true), make_packet(20),
                    make_packet(30)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 4});

  const auto before = core::sync_wait(demux.next());
  ASSERT_TRUE(before.has_value());
  EXPECT_EQ(before.value().packet.pts, ms(0));
  EXPECT_EQ(demux.segment(), 0u);
  EXPECT_EQ(demux.pending_lookahead(), 1u);

  const auto discontinuity = core::sync_wait(demux.next());
  ASSERT_TRUE(discontinuity.has_value());
  EXPECT_TRUE(discontinuity.value().discontinuity);
  EXPECT_EQ(discontinuity.value().packet.pts, ms(10));
  // 旧预读被清空，段号递增。
  EXPECT_EQ(demux.pending_lookahead(), 0u);
  EXPECT_EQ(demux.segment(), 1u);

  const auto after = core::sync_wait(demux.next());
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after.value().packet.pts, ms(20));
  EXPECT_EQ(demux.segment(), 1u);
}

TEST(ClipDemuxer, SeekResetsLookaheadAndIncrementsSegment) {
  FakeSource source;
  source.packets = {make_packet(0), make_packet(100), make_packet(200)};

  core::InlineExecutor io;
  core::InlineExecutor consumer;
  ClipDemuxer demux(source, io, consumer,
                    ClipDemuxer::Config{StreamKind::video, 0, DemuxRange{}, 2});

  ASSERT_TRUE(core::sync_wait(demux.next()).has_value());
  ASSERT_TRUE(core::sync_wait(demux.seek(ms(150))).ok());
  EXPECT_EQ(source.seek_calls, 1);
  EXPECT_EQ(source.last_seek, ms(150));
  EXPECT_EQ(demux.pending_lookahead(), 0u);
  EXPECT_EQ(demux.segment(), 1u);

  const auto packet = core::sync_wait(demux.next());
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().packet.pts, ms(200));
}

TEST(FrameReorderBuffer, ReleasesBFramePacketsInPresentationOrder) {
  // 解码顺序 I0、P133、B66、B33、B100；解码器按呈现顺序输出，不做重排深度猜测。
  FrameReorderBuffer reorder;

  reorder.push(decoded_at(0));
  // 已解出的最大 pts=0 尚未到达目标 100：目标帧还没到，不能释放。
  EXPECT_FALSE(reorder.take_for(ms(100)).has_value());

  const auto first = reorder.take_for(ms(0));
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->pts, ms(0));

  reorder.push(decoded_at(133));
  reorder.push(decoded_at(66));
  reorder.push(decoded_at(33));
  reorder.push(decoded_at(100));
  // 已解出的最大 pts=133 越过 33，B33 已是安全点。
  const auto second = reorder.take_for(ms(33));
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->pts, ms(33));

  const auto third = reorder.take_for(ms(66));
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(third->pts, ms(66));

  const auto fourth = reorder.take_for(ms(100));
  ASSERT_TRUE(fourth.has_value());
  EXPECT_EQ(fourth->pts, ms(100));

  const auto fifth = reorder.take_for(ms(133));
  ASSERT_TRUE(fifth.has_value());
  EXPECT_EQ(fifth->pts, ms(133));

  EXPECT_TRUE(reorder.empty());
  EXPECT_FALSE(reorder.take_for(ms(133)).has_value());
}

TEST(FrameReorderBuffer, ClearDropsStateAndDuplicatesAreIgnored) {
  FrameReorderBuffer reorder;
  reorder.push(decoded_at(10));
  reorder.push(decoded_at(10));
  EXPECT_EQ(reorder.size(), 1u);

  reorder.mark_end();
  reorder.clear();
  EXPECT_TRUE(reorder.empty());
  EXPECT_FALSE(reorder.end_of_stream());
}
