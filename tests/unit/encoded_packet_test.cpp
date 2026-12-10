// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/ffmpeg/encoded_packet.hpp"
#include "support/test_framework.hpp"

extern "C" {
#include <libavcodec/packet.h>
}

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::adopt_native_packet;

}  // namespace

TEST(EncodedPacket, DefaultsDoNotOwnData) {
  EncodedPacket packet;
  EXPECT_TRUE(packet.data.empty());
  EXPECT_TRUE(packet.side_data.empty());
  EXPECT_FALSE(static_cast<bool>(packet.owner));
  EXPECT_EQ(packet.kind, mediaflow::ffmpeg::StreamKind::video);
  EXPECT_EQ(packet.bitstream_format, mediaflow::ffmpeg::BitstreamFormat::avcc);
}

TEST(EncodedPacket, CopiesShareOneOwnerAndReleaseOnce) {
  int releases = 0;
  std::uint64_t anchor = 0;

  {
    EncodedPacket base;
    base.data = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(&anchor), sizeof(anchor));
    base.owner = std::shared_ptr<const void>(
        static_cast<const void*>(&anchor), [&releases](const void*) { ++releases; });

    {
      EncodedPacket first = base;
      EncodedPacket second = base;
      EncodedPacket third = first;
      EXPECT_EQ(first.data.data(), base.data.data());
      EXPECT_EQ(third.data.size(), sizeof(anchor));
      EXPECT_EQ(releases, 0);
    }
    // 临时拷贝已销毁，但 base 仍持有所有者。
    EXPECT_EQ(releases, 0);
  }

  // 全部引用销毁后才释放一次。
  EXPECT_EQ(releases, 1);
}

TEST(EncodedPacket, AdoptKeepsNativeBufferAliveWithoutCopying) {
  AVPacket* native = av_packet_alloc();
  ASSERT_TRUE(native != nullptr);
  ASSERT_EQ(av_new_packet(native, 8), 0);
  const std::uint8_t pattern[8] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F};
  std::memcpy(native->data, pattern, sizeof(pattern));
  const std::uint8_t* native_bytes = native->data;

  auto adopted = adopt_native_packet(native);
  ASSERT_TRUE(adopted.has_value());
  EXPECT_EQ(adopted.value().data.data(), native_bytes);  // 同一份字节，未拷贝
  EXPECT_EQ(adopted.value().data.size(), sizeof(pattern));
  EXPECT_TRUE(static_cast<bool>(adopted.value().owner));

  EncodedPacket copy = adopted.value();
  EXPECT_EQ(copy.data.data(), native_bytes);

  // 源包释放后，接管者仍持有底层缓冲。
  av_packet_unref(native);
  av_packet_free(&native);
  EXPECT_EQ(std::memcmp(copy.data.data(), pattern, sizeof(pattern)), 0);
}

TEST(EncodedPacket, AdoptRejectsEmptyOrNullNativePacket) {
  AVPacket* empty = av_packet_alloc();
  ASSERT_TRUE(empty != nullptr);
  auto empty_result = adopt_native_packet(empty);
  EXPECT_FALSE(empty_result.has_value());
  EXPECT_EQ(empty_result.error(), ErrorCode::invalid_argument);
  av_packet_free(&empty);

  auto null_result = adopt_native_packet(nullptr);
  EXPECT_FALSE(null_result.has_value());
  EXPECT_EQ(null_result.error(), ErrorCode::invalid_argument);
}
