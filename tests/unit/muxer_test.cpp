// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/mock/mock_muxer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::hal::AudioStreamParams;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::MockMuxer;
using mediaflow::hal::MuxOptions;
using mediaflow::hal::StreamKind;
using mediaflow::hal::StreamParams;
using mediaflow::hal::VideoStreamParams;

std::array<StreamParams, 2> av_streams() {
  std::array<StreamParams, 2> streams{};

  streams[0].kind = StreamKind::video;
  streams[0].video.codec = mediaflow::hal::VideoCodec::h264;
  streams[0].video.width = 1920;
  streams[0].video.height = 1080;
  streams[0].video.frame_duration = std::chrono::milliseconds(33);

  streams[1].kind = StreamKind::audio;
  streams[1].audio.sample_rate = 48000;
  streams[1].audio.channel_count = 2;
  streams[1].audio.frame_duration = std::chrono::milliseconds(21);

  return streams;
}

EncodedPacket make_packet(std::uint8_t stream_index, StreamKind kind,
                          std::chrono::milliseconds pts) {
  EncodedPacket packet;
  packet.stream_index = stream_index;
  packet.kind = kind;
  packet.pts = pts;
  packet.is_key_frame = true;
  return packet;
}

}  // namespace

TEST(Muxer, OpenValidatesParams) {
  MockMuxer muxer;
  auto streams = av_streams();

  EXPECT_EQ(muxer.open("", "mp4", streams).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(muxer.open("out.mp4", "", streams).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(muxer.open("out.mp4", "mp4", std::span<const StreamParams>()).error(),
            ErrorCode::invalid_argument);

  auto bad_video = av_streams();
  bad_video[0].video.width = 0;
  EXPECT_EQ(muxer.open("out.mp4", "mp4", bad_video).error(), ErrorCode::invalid_argument);

  auto bad_audio = av_streams();
  bad_audio[1].audio.sample_rate = 0;
  EXPECT_EQ(muxer.open("out.mp4", "mp4", bad_audio).error(), ErrorCode::invalid_argument);
}

TEST(Muxer, LifecycleRequiresHeaderBeforePackets) {
  MockMuxer muxer;
  EXPECT_EQ(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::not_ready);

  const auto streams = av_streams();
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  EXPECT_EQ(muxer.write_trailer().error(), ErrorCode::not_ready);
  EXPECT_EQ(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::not_ready);

  ASSERT_TRUE(muxer.write_header().ok());
  EXPECT_EQ(muxer.write_header().error(), ErrorCode::invalid_argument);

  ASSERT_TRUE(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(0)))
                  .ok());
  ASSERT_TRUE(muxer.write_trailer().ok());
  EXPECT_EQ(muxer.write_trailer().error(), ErrorCode::invalid_argument);

  // trailer 之后不再接受包。
  EXPECT_EQ(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(40)))
                .error(),
            ErrorCode::not_ready);
}

TEST(Muxer, PerStreamPtsMustStrictlyIncrease) {
  MockMuxer muxer;
  const auto streams = av_streams();
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  EXPECT_TRUE(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(100)))
                  .ok());
  EXPECT_EQ(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(80)))
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(100)))
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_TRUE(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(120)))
                  .ok());

  EXPECT_EQ(muxer.packet_count(0), static_cast<std::size_t>(2));
  EXPECT_EQ(muxer.last_pts(0), std::chrono::milliseconds(120));
}

TEST(Muxer, CrossStreamSameTimestampAccepted) {
  MockMuxer muxer;
  const auto streams = av_streams();
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  EXPECT_TRUE(muxer.submit_packet(make_packet(1, StreamKind::audio, std::chrono::milliseconds(0)))
                  .ok());
  EXPECT_TRUE(muxer.submit_packet(make_packet(0, StreamKind::video, std::chrono::milliseconds(0)))
                  .ok());

  EXPECT_EQ(muxer.packet_count(0), static_cast<std::size_t>(1));
  EXPECT_EQ(muxer.packet_count(1), static_cast<std::size_t>(1));
}

TEST(Muxer, RejectsUnknownStreamIndex) {
  MockMuxer muxer;
  const auto streams = av_streams();
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  ASSERT_TRUE(muxer.write_header().ok());

  EXPECT_EQ(muxer.submit_packet(make_packet(2, StreamKind::video, std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);
}

TEST(Muxer, InterleaveOptionFixedAtOpen) {
  MockMuxer muxer;
  const auto streams = av_streams();

  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());
  EXPECT_TRUE(muxer.interleave());
  muxer.close();

  MuxOptions options;
  options.interleave = false;
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams, options).ok());
  EXPECT_FALSE(muxer.interleave());
}

TEST(Muxer, CloseAllowsReopen) {
  MockMuxer muxer;
  const auto streams = av_streams();
  ASSERT_TRUE(muxer.open("out.mp4", "mp4", streams).ok());

  // 打开状态下重复 open 属于调用方违约。
  EXPECT_EQ(muxer.open("other.mp4", "mp4", streams).error(), ErrorCode::invalid_argument);

  muxer.close();
  EXPECT_FALSE(muxer.opened());
  EXPECT_EQ(muxer.stream_count(), static_cast<std::size_t>(0));

  ASSERT_TRUE(muxer.open("other.mp4", "mov", streams).ok());
  EXPECT_TRUE(muxer.opened());
  EXPECT_EQ(muxer.stream_count(), static_cast<std::size_t>(2));
}
