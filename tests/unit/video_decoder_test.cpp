// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "support/test_framework.hpp"

// mock 工厂函数：定义在 mock_video_decoder.cpp 的 mediaflow::hal 命名空间里。
// extern 声明放全局，避免落在 anonymous namespace 内变成 static 内部链接。
namespace mediaflow::hal {
std::unique_ptr<IVideoDecoder> mediaflow_hal_create_mock_video_decoder(
    std::chrono::nanoseconds fixed_latency);
}  // namespace mediaflow::hal

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FrameRef;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::hal::BitDepth;
using mediaflow::hal::ColorPrimaries;
using mediaflow::hal::ColorRange;
using mediaflow::hal::DecoderConfig;
using mediaflow::hal::DecoderCapabilities;
using mediaflow::hal::DecodedFrame;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::IVideoDecoder;
using mediaflow::hal::MatrixCoefficients;
using mediaflow::hal::TransferFunction;

VideoToken make_token(mediaflow::core::TokenId id) {
  VideoToken token;
  token.context.id = id;
  token.context.epoch = 1;
  token.timeline_ts = std::chrono::milliseconds(id * 33);
  return token;
}

EncodedPacket make_packet(std::vector<std::uint8_t> data,
                          std::chrono::nanoseconds pts,
                          bool key_frame = false) {
  EncodedPacket packet;
  packet.data = std::span<const std::uint8_t>(data.data(), data.size());
  packet.pts = pts;
  packet.is_key_frame = key_frame;
  return packet;
}

std::unique_ptr<IVideoDecoder> make_decoder(
    std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(2)) {
  return mediaflow::hal::mediaflow_hal_create_mock_video_decoder(fixed_latency);
}

}  // namespace

TEST(VideoDecoder, MockConfigFlowsSubmitAndRetrieve) {
  auto decoder = make_decoder(std::chrono::milliseconds(5));

  DecoderCapabilities caps = decoder->query_capabilities();
  EXPECT_EQ(caps.codec, std::string_view("h264"));
  EXPECT_TRUE(caps.max_width >= 1280);
  EXPECT_TRUE(caps.max_height >= 720);

  std::vector<std::uint8_t> sample{0x00, 0x00, 0x01, 0x67};
  EXPECT_EQ(decoder->submit_packet(make_packet(sample, std::chrono::milliseconds(0))).error(),
            ErrorCode::not_ready);

  DecoderConfig config;
  config.width = 1280;
  config.height = 720;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  EXPECT_TRUE(decoder->configure(config).ok());

  EXPECT_TRUE(decoder->submit_packet(make_packet(sample, std::chrono::milliseconds(0), true)).ok());
  EXPECT_TRUE(decoder->submit_packet(make_packet(sample, std::chrono::milliseconds(33), false)).ok());

  Expected<DecodedFrame> first = mediaflow::core::sync_wait(decoder->retrieve(make_token(1)));
  ASSERT_TRUE(first.has_value());
  EXPECT_TRUE(first.value().frame.valid());
  EXPECT_EQ(first.value().pts, std::chrono::milliseconds(0));
  EXPECT_EQ(first.value().decode_latency, std::chrono::milliseconds(5));
  EXPECT_EQ(first.value().completion_fence, static_cast<std::uint64_t>(0));

  Expected<DecodedFrame> second = mediaflow::core::sync_wait(decoder->retrieve(make_token(2)));
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second.value().pts, std::chrono::milliseconds(33));

  Expected<DecodedFrame> drained = mediaflow::core::sync_wait(decoder->retrieve(make_token(3)));
  EXPECT_FALSE(drained.has_value());
  EXPECT_EQ(drained.error(), ErrorCode::invalid_argument);

  EXPECT_EQ(decoder->latency(), std::chrono::milliseconds(5));
}

TEST(VideoDecoder, FlushDiscardsPendingPackets) {
  auto decoder = make_decoder();
  DecoderConfig config;
  config.width = 640;
  config.height = 480;
  ASSERT_TRUE(decoder->configure(config).ok());

  std::vector<std::uint8_t> sample{0x01, 0x02, 0x03};
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(decoder->submit_packet(
                    make_packet(sample, std::chrono::milliseconds(i * 33)))
                    .ok());
  }

  EXPECT_TRUE(decoder->flush().ok());

  Expected<DecodedFrame> result = mediaflow::core::sync_wait(decoder->retrieve(make_token(10)));
  EXPECT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), ErrorCode::invalid_argument);
}

TEST(VideoDecoder, EmptyPacketRejected) {
  auto decoder = make_decoder();
  DecoderConfig config;
  config.width = 640;
  config.height = 480;
  ASSERT_TRUE(decoder->configure(config).ok());

  EncodedPacket empty;
  Status s = decoder->submit_packet(empty);
  EXPECT_EQ(s.error(), ErrorCode::invalid_argument);
}

TEST(VideoDecoder, ConfigureWithZeroDimensionRejected) {
  auto decoder = make_decoder();

  DecoderConfig bad;
  bad.width = 0;
  bad.height = 1080;
  EXPECT_EQ(decoder->configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 1920;
  bad.height = 0;
  EXPECT_EQ(decoder->configure(bad).error(), ErrorCode::invalid_argument);
}

TEST(VideoDecoder, DecodedFrameCarriesConfiguredColorInfo) {
  auto decoder = make_decoder();
  DecoderConfig config;
  config.width = 1920;
  config.height = 1080;
  config.output_color.primaries = ColorPrimaries::bt2020;
  config.output_color.transfer = TransferFunction::pq;
  config.output_color.matrix = MatrixCoefficients::bt2020_ncl;
  config.output_color.range = ColorRange::limited;
  config.output_color.bit_depth = BitDepth::bit10;
  ASSERT_TRUE(decoder->configure(config).ok());

  std::vector<std::uint8_t> sample{0x00, 0x00, 0x01, 0x67};
  ASSERT_TRUE(decoder->submit_packet(make_packet(sample, std::chrono::milliseconds(0), true)).ok());

  Expected<DecodedFrame> decoded = mediaflow::core::sync_wait(decoder->retrieve(make_token(1)));
  ASSERT_TRUE(decoded.has_value());
  // 色彩随帧输出，下游不得按码流/平台猜测。
  EXPECT_TRUE(decoded.value().color == config.output_color);
  EXPECT_TRUE(decoded.value().color.hdr());
  EXPECT_EQ(decoded.value().color.bit_depth, BitDepth::bit10);
}

TEST(VideoDecoder, PacketWithSideDataAccepted) {
  auto decoder = make_decoder();
  DecoderConfig config;
  config.width = 640;
  config.height = 480;
  ASSERT_TRUE(decoder->configure(config).ok());

  std::vector<std::uint8_t> sample{0x00, 0x00, 0x01, 0x67};
  std::vector<std::uint8_t> rpu{0x19, 0x08, 0x00};
  const std::array<mediaflow::hal::SideDataEntry, 1> side_data{
      mediaflow::hal::SideDataEntry{
          mediaflow::hal::SideDataType::dolby_vision_rpu,
          std::span<const std::uint8_t>(rpu.data(), rpu.size())}};

  EncodedPacket packet = make_packet(sample, std::chrono::milliseconds(0), true);
  packet.side_data = side_data;
  ASSERT_TRUE(decoder->submit_packet(packet).ok());

  Expected<DecodedFrame> decoded = mediaflow::core::sync_wait(decoder->retrieve(make_token(1)));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(decoded.value().frame.valid());
}
