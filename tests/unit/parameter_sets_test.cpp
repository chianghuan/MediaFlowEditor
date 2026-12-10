// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <utility>
#include <vector>

#include "mediaflow/ffmpeg/parameter_sets.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::ffmpeg::ParameterSetSource;
using mediaflow::ffmpeg::ParameterSetStore;
using mediaflow::ffmpeg::VideoCodec;

std::vector<std::uint8_t> annex_b(std::initializer_list<std::vector<std::uint8_t>> nals) {
  std::vector<std::uint8_t> packet;
  for (const auto& nal : nals) {
    packet.insert(packet.end(), {0, 0, 0, 1});
    packet.insert(packet.end(), nal.begin(), nal.end());
  }
  return packet;
}

std::vector<std::uint8_t> avcc_extradata(const std::vector<std::uint8_t>& sps,
                                         const std::vector<std::uint8_t>& pps) {
  std::vector<std::uint8_t> out{1, sps[1], sps[2], sps[3], 0xFF,
                                static_cast<std::uint8_t>(0xE0 | 1)};
  out.push_back(static_cast<std::uint8_t>(sps.size() >> 8));
  out.push_back(static_cast<std::uint8_t>(sps.size() & 0xFF));
  out.insert(out.end(), sps.begin(), sps.end());
  out.push_back(1);
  out.push_back(static_cast<std::uint8_t>(pps.size() >> 8));
  out.push_back(static_cast<std::uint8_t>(pps.size() & 0xFF));
  out.insert(out.end(), pps.begin(), pps.end());
  return out;
}

std::vector<std::uint8_t> hvcc_extradata(
    std::initializer_list<std::pair<int, std::vector<std::uint8_t>>> arrays) {
  std::vector<std::uint8_t> out(23, 0);
  out[0] = 1;
  out[22] = static_cast<std::uint8_t>(arrays.size());
  for (const auto& [type, nal] : arrays) {
    out.push_back(static_cast<std::uint8_t>(type));
    out.push_back(0);
    out.push_back(1);
    out.push_back(static_cast<std::uint8_t>(nal.size() >> 8));
    out.push_back(static_cast<std::uint8_t>(nal.size() & 0xFF));
    out.insert(out.end(), nal.begin(), nal.end());
  }
  return out;
}

bool same_bytes(std::span<const std::uint8_t> actual, const std::vector<std::uint8_t>& expected) {
  return actual.size() == expected.size() &&
         std::equal(actual.begin(), actual.end(), expected.begin());
}

}  // namespace

TEST(ParameterSets, H264ExtradataAndInBandYieldSameSequence) {
  const std::vector<std::uint8_t> sps{0x67, 0x42, 0x00, 0x1F, 0xAB};
  const std::vector<std::uint8_t> pps{0x68, 0xCE, 0x3C, 0x80};

  ParameterSetStore from_extradata;
  const auto extradata = avcc_extradata(sps, pps);
  ASSERT_TRUE(from_extradata
                  .parse_extradata(std::span<const std::uint8_t>(extradata), VideoCodec::h264)
                  .ok());
  ASSERT_EQ(from_extradata.sets().size(), 2U);
  EXPECT_TRUE(same_bytes(from_extradata.sets()[0], sps));
  EXPECT_TRUE(same_bytes(from_extradata.sets()[1], pps));
  EXPECT_EQ(from_extradata.source(), ParameterSetSource::extradata);

  ParameterSetStore from_packet;
  const auto packet = annex_b({sps, pps});
  const auto scan = from_packet.scan_annexb(std::span<const std::uint8_t>(packet),
                                            VideoCodec::h264);
  EXPECT_TRUE(scan.found);
  EXPECT_EQ(scan.offset, 0U);
  ASSERT_EQ(from_packet.sets().size(), 2U);
  EXPECT_TRUE(same_bytes(from_packet.sets()[0], sps));
  EXPECT_TRUE(same_bytes(from_packet.sets()[1], pps));
  EXPECT_EQ(from_packet.source(), ParameterSetSource::in_band);
}

TEST(ParameterSets, InBandOffsetPointsAtFirstParameterSet) {
  const std::vector<std::uint8_t> aud{0x09, 0xF0};
  const std::vector<std::uint8_t> sps{0x67, 0x42, 0x00, 0x1F};
  const std::vector<std::uint8_t> pps{0x68, 0xCE};

  ParameterSetStore store;
  const auto packet = annex_b({aud, sps, pps});
  const auto scan =
      store.scan_annexb(std::span<const std::uint8_t>(packet), VideoCodec::h264);
  EXPECT_TRUE(scan.found);
  EXPECT_EQ(scan.offset, 6U);  // 跳过 4 字节起始码 + 2 字节 AUD
  ASSERT_EQ(store.sets().size(), 2U);
  EXPECT_TRUE(same_bytes(store.sets()[0], sps));
}

TEST(ParameterSets, HevcExtradataIsOrderedVpsSpsPpsRegardlessOfArrayOrder) {
  const std::vector<std::uint8_t> vps{0x40, 0x01, 0x0C};
  const std::vector<std::uint8_t> sps{0x42, 0x01, 0x01};
  const std::vector<std::uint8_t> pps{0x44, 0x01, 0xC0};

  // 数组故意以 SPS / PPS / VPS 顺序写入，解析结果仍必须是 VPS, SPS, PPS。
  const auto extradata = hvcc_extradata({{33, sps}, {34, pps}, {32, vps}});
  ParameterSetStore store;
  ASSERT_TRUE(store
                  .parse_extradata(std::span<const std::uint8_t>(extradata), VideoCodec::hevc)
                  .ok());
  ASSERT_EQ(store.sets().size(), 3U);
  EXPECT_TRUE(same_bytes(store.sets()[0], vps));
  EXPECT_TRUE(same_bytes(store.sets()[1], sps));
  EXPECT_TRUE(same_bytes(store.sets()[2], pps));

  ParameterSetStore from_packet;
  const auto packet = annex_b({vps, sps, pps});
  const auto scan =
      from_packet.scan_annexb(std::span<const std::uint8_t>(packet), VideoCodec::hevc);
  EXPECT_TRUE(scan.found);
  ASSERT_EQ(from_packet.sets().size(), 3U);
  EXPECT_TRUE(same_bytes(from_packet.sets()[0], vps));
  EXPECT_TRUE(same_bytes(from_packet.sets()[1], sps));
  EXPECT_TRUE(same_bytes(from_packet.sets()[2], pps));
}

TEST(ParameterSets, AnnexBExtradataIsAccepted) {
  const std::vector<std::uint8_t> sps{0x67, 0x64, 0x00, 0x28};
  const std::vector<std::uint8_t> pps{0x68, 0xEE, 0x3C};
  const auto extradata = annex_b({sps, pps});

  ParameterSetStore store;
  ASSERT_TRUE(store
                  .parse_extradata(std::span<const std::uint8_t>(extradata), VideoCodec::h264)
                  .ok());
  ASSERT_EQ(store.sets().size(), 2U);
  EXPECT_EQ(store.source(), ParameterSetSource::extradata);
  EXPECT_TRUE(same_bytes(store.sets()[0], sps));
}

TEST(ParameterSets, MalformedExtradataIsRejectedAndCleared) {
  ParameterSetStore store;
  // 声明 SPS 长度为 16，但数据只剩 1 字节。
  const std::vector<std::uint8_t> broken{1, 0x42, 0x00, 0x1F, 0xFF, 0xE1, 0x00, 0x10, 0x67};
  const auto status =
      store.parse_extradata(std::span<const std::uint8_t>(broken), VideoCodec::h264);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error(), ErrorCode::invalid_argument);
  EXPECT_TRUE(store.empty());
}

TEST(ParameterSets, PacketWithoutParameterSetsReportsNotFound) {
  const std::vector<std::uint8_t> idr{0x65, 0x88, 0x84, 0x00};
  ParameterSetStore store;
  const auto packet = annex_b({idr});
  const auto scan =
      store.scan_annexb(std::span<const std::uint8_t>(packet), VideoCodec::h264);
  EXPECT_FALSE(scan.found);
  EXPECT_TRUE(store.empty());
  EXPECT_EQ(store.source(), ParameterSetSource::none);
}
