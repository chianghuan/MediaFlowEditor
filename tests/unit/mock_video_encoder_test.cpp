// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/mock/mock_video_encoder.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::MockVideoEncoder;
using mediaflow::hal::StreamKind;
using mediaflow::hal::VideoCodec;
using mediaflow::hal::VideoEncoderConfig;

VideoEncoderConfig make_config(std::uint32_t width = 640, std::uint32_t height = 360) {
  VideoEncoderConfig config;
  config.codec = VideoCodec::h264;
  config.width = width;
  config.height = height;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  config.bitrate = 4'000'000;
  return config;
}

FrameRef make_frame(FrameBufferPool& pool) { return FrameRef(pool.acquire()); }

}  // namespace

TEST(MockVideoEncoder, SubmitRequiresConfigure) {
  MockVideoEncoder encoder;
  FrameBufferPool pool(mediaflow::core::byte_buffer_traits(16));

  EXPECT_EQ(encoder.submit_frame(make_frame(pool), std::chrono::milliseconds(0)).error(),
            ErrorCode::not_ready);
  EXPECT_EQ(encoder.stream_params().width, static_cast<std::uint32_t>(0));

  Expected<EncodedPacket> packet = mediaflow::core::sync_wait(encoder.retrieve_packet());
  ASSERT_FALSE(packet.has_value());
  EXPECT_EQ(packet.error(), ErrorCode::not_ready);
}

TEST(MockVideoEncoder, ConfigureRejectsInvalidParams) {
  MockVideoEncoder encoder;

  EXPECT_EQ(encoder.configure(make_config(0, 360)).error(), ErrorCode::invalid_argument);

  VideoEncoderConfig zero_fps = make_config();
  zero_fps.fps_numerator = 0;
  EXPECT_EQ(encoder.configure(zero_fps).error(), ErrorCode::invalid_argument);

  VideoEncoderConfig other_codec = make_config();
  other_codec.codec = VideoCodec::hevc;
  EXPECT_EQ(encoder.configure(other_codec).error(), ErrorCode::unsupported_format);

  EXPECT_EQ(encoder.configure(make_config(7680, 4320)).error(), ErrorCode::unsupported_format);
}

TEST(MockVideoEncoder, StreamParamsReflectConfig) {
  MockVideoEncoder encoder;
  ASSERT_TRUE(encoder.configure(make_config(1280, 720)).ok());

  const auto params = encoder.stream_params();
  EXPECT_EQ(params.codec, VideoCodec::h264);
  EXPECT_EQ(params.width, static_cast<std::uint32_t>(1280));
  EXPECT_EQ(params.height, static_cast<std::uint32_t>(720));
  EXPECT_EQ(params.frame_duration, std::chrono::nanoseconds(33'333'333));

  ASSERT_EQ(params.parameter_sets.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(params.parameter_sets[0][0], static_cast<std::uint8_t>(0x67));
  EXPECT_EQ(params.parameter_sets[1][0], static_cast<std::uint8_t>(0x68));
}

TEST(MockVideoEncoder, SubmitAndRetrievePreservesOrderAndPts) {
  MockVideoEncoder encoder;
  FrameBufferPool pool(mediaflow::core::byte_buffer_traits(16));
  ASSERT_TRUE(encoder.configure(make_config()).ok());

  EXPECT_TRUE(encoder.submit_frame(make_frame(pool), std::chrono::milliseconds(0)).ok());
  EXPECT_TRUE(encoder.submit_frame(make_frame(pool), std::chrono::milliseconds(33)).ok());
  EXPECT_EQ(encoder.pending_packets(), static_cast<std::size_t>(2));
  EXPECT_EQ(encoder.submitted_count(), static_cast<std::size_t>(2));

  Expected<EncodedPacket> first = mediaflow::core::sync_wait(encoder.retrieve_packet());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first.value().pts, std::chrono::milliseconds(0));
  EXPECT_EQ(first.value().kind, StreamKind::video);
  EXPECT_EQ(first.value().stream_index, static_cast<std::uint8_t>(0));
  EXPECT_TRUE(first.value().is_key_frame);
  EXPECT_TRUE(first.value().contains_parameter_sets);

  Expected<EncodedPacket> second = mediaflow::core::sync_wait(encoder.retrieve_packet());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second.value().pts, std::chrono::milliseconds(33));
  EXPECT_FALSE(second.value().is_key_frame);

  Expected<EncodedPacket> drained = mediaflow::core::sync_wait(encoder.retrieve_packet());
  ASSERT_FALSE(drained.has_value());
  EXPECT_EQ(drained.error(), ErrorCode::invalid_argument);
  EXPECT_EQ(encoder.packet_count(), static_cast<std::size_t>(2));
}

TEST(MockVideoEncoder, FlushKeepsAcceptedFrames) {
  MockVideoEncoder encoder;
  FrameBufferPool pool(mediaflow::core::byte_buffer_traits(16));
  ASSERT_TRUE(encoder.configure(make_config()).ok());
  ASSERT_TRUE(encoder.submit_frame(make_frame(pool), std::chrono::milliseconds(0)).ok());

  EXPECT_TRUE(encoder.flush().ok());
  EXPECT_EQ(encoder.pending_packets(), static_cast<std::size_t>(1));
  EXPECT_TRUE(mediaflow::core::sync_wait(encoder.retrieve_packet()).has_value());
}

TEST(MockVideoEncoder, RejectsInvalidFrame) {
  MockVideoEncoder encoder;
  ASSERT_TRUE(encoder.configure(make_config()).ok());

  EXPECT_EQ(encoder.submit_frame(FrameRef{}, std::chrono::milliseconds(0)).error(),
            ErrorCode::invalid_argument);
}
