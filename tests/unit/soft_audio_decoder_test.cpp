// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::TokenContext;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::FFmpegSoftAudioDecoder;
using mediaflow::ffmpeg::MultiStreamReader;
using mediaflow::ffmpeg::PcmBlock;
using mediaflow::ffmpeg::SoftAudioDecoderConfig;
using mediaflow::ffmpeg::StreamInfo;
using mediaflow::ffmpeg::StreamKind;

const char* require_media() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return nullptr;
  }
  return path;
}

SoftAudioDecoderConfig make_config(const StreamInfo& info) {
  SoftAudioDecoderConfig config;
  config.codec = info.audio.codec_name;
  for (const auto& set : info.audio.parameter_sets) {
    config.parameter_sets.push_back(set);
  }
  return config;
}

EncodedPacket make_packet(std::span<const std::uint8_t> data, StreamKind kind,
                          std::chrono::nanoseconds pts) {
  EncodedPacket packet;
  packet.data = data;
  packet.kind = kind;
  packet.pts = pts;
  packet.dts = pts;
  return packet;
}

}  // namespace

TEST(SoftAudioDecoder, ConfigureRejectsEmptyOrUnknownCodec) {
  FFmpegSoftAudioDecoder decoder;

  EXPECT_EQ(decoder.configure(SoftAudioDecoderConfig{}).error(), ErrorCode::invalid_argument);

  SoftAudioDecoderConfig unknown;
  unknown.codec = "flac";
  EXPECT_EQ(decoder.configure(unknown).error(), ErrorCode::unsupported_format);

  SoftAudioDecoderConfig mp3;
  mp3.codec = "mp3";
  EXPECT_TRUE(decoder.configure(mp3).ok());

  SoftAudioDecoderConfig aac;
  aac.codec = "aac";
  EXPECT_TRUE(decoder.configure(aac).ok());
}

TEST(SoftAudioDecoder, SubmitRequiresConfigureAndAudioPackets) {
  FFmpegSoftAudioDecoder decoder;
  std::vector<std::uint8_t> sample{0xFF, 0xFB, 0x90, 0x64};
  EXPECT_EQ(decoder.submit_packet(make_packet(sample, StreamKind::audio,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::not_ready);

  SoftAudioDecoderConfig config;
  config.codec = "mp3";
  ASSERT_TRUE(decoder.configure(config).ok());

  EXPECT_EQ(decoder.submit_packet(make_packet({}, StreamKind::audio,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.submit_packet(make_packet(sample, StreamKind::video,
                                              std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);

  // 未提交任何包时没有可输出数据，也不得阻塞。
  auto block = mediaflow::core::sync_wait(decoder.retrieve(TokenContext{}));
  EXPECT_EQ(block.error(), ErrorCode::not_ready);
}

TEST(SoftAudioDecoder, FlushDropsQueuedPackets) {
  FFmpegSoftAudioDecoder decoder;
  SoftAudioDecoderConfig config;
  config.codec = "mp3";
  ASSERT_TRUE(decoder.configure(config).ok());

  const std::vector<std::uint8_t> sample{0xFF, 0xFB, 0x90, 0x64};
  ASSERT_TRUE(decoder.submit_packet(make_packet(sample, StreamKind::audio,
                                                std::chrono::milliseconds(0)))
                  .ok());
  ASSERT_TRUE(decoder.flush().ok());

  auto block = mediaflow::core::sync_wait(decoder.retrieve(TokenContext{}));
  EXPECT_EQ(block.error(), ErrorCode::not_ready);
}

TEST(SoftAudioDecoder, DecodesContainerAudioToPlanarF32) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MultiStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());

  const StreamInfo* audio_info = nullptr;
  for (const StreamInfo& stream : opened.value().streams) {
    if (stream.kind == StreamKind::audio) {
      audio_info = &stream;
      break;
    }
  }
  if (audio_info == nullptr) {
    std::fprintf(stderr, "    note: media has no audio stream, decode check skipped\n");
    return;
  }
  if (audio_info->audio.codec_name != "mp3" && audio_info->audio.codec_name != "aac") {
    std::fprintf(stderr, "    note: media audio codec %s not covered, check skipped\n",
                 audio_info->audio.codec_name.c_str());
    return;
  }

  FFmpegSoftAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(make_config(*audio_info)).ok());

  constexpr std::size_t kPacketLimit = 60;
  std::vector<PcmBlock> blocks;
  std::vector<EncodedPacket> submitted;
  for (std::size_t i = 0; i < kPacketLimit; ++i) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
    if (!next) {
      break;
    }
    EncodedPacket packet = std::move(next).value();
    submitted.push_back(packet);
    ASSERT_TRUE(decoder.submit_packet(packet).ok());
    for (;;) {
      auto decoded = mediaflow::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!decoded) {
        break;
      }
      blocks.push_back(std::move(decoded).value());
    }
  }

  ASSERT_FALSE(blocks.empty());
  EXPECT_EQ(blocks.front().sample_rate, audio_info->audio.sample_rate);
  EXPECT_EQ(blocks.front().channel_count, audio_info->audio.channel_count);

  std::size_t total_frames = 0;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    EXPECT_TRUE(blocks[i].samples.valid());
    EXPECT_TRUE(blocks[i].frame_count > 0);
    EXPECT_TRUE(blocks[i].samples.size() >=
                static_cast<std::size_t>(blocks[i].channel_count) * blocks[i].frame_count *
                    sizeof(float));
    total_frames += blocks[i].frame_count;
    if (i > 0) {
      // 解码输出的呈现时间不得回退。
      EXPECT_TRUE(blocks[i].pts >= blocks[i - 1].pts);
    }
    // 样本应落在 float PCM 的合理范围内，防止把错误格式当成平面 f32。
    const float* samples = blocks[i].samples.as<float>();
    const std::size_t count =
        static_cast<std::size_t>(blocks[i].channel_count) * blocks[i].frame_count;
    bool in_range = true;
    for (std::size_t s = 0; s < count; ++s) {
      if (!std::isfinite(samples[s]) || std::fabs(samples[s]) > 4.0F) {
        in_range = false;
        break;
      }
    }
    EXPECT_TRUE(in_range);
  }

  // 解码样本总时长应与时间戳跨度加末块时长一致：允许两帧的编码器延迟误差。
  const auto span = blocks.back().pts - blocks.front().pts;
  const double span_frames =
      static_cast<double>(span.count()) * blocks.front().sample_rate / 1'000'000'000.0;
  const double expected_frames = span_frames + static_cast<double>(blocks.back().frame_count);
  const double tolerance = 2.0 * static_cast<double>(blocks.front().frame_count);
  EXPECT_NEAR(static_cast<double>(total_frames), expected_frames, tolerance);
}
