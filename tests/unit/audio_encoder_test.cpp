// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/ffmpeg/audio_encoder.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"
#include "mediaflow/hal/muxer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Logger;
using mediaflow::core::LogLevel;
using mediaflow::core::TokenContext;
using mediaflow::core::TokenTracer;
using mediaflow::core::TraceContext;
using mediaflow::core::error_message;
using mediaflow::ffmpeg::AudioEncoder;
using mediaflow::ffmpeg::AudioEncoderConfig;
using mediaflow::ffmpeg::AudioEncoderOptions;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::FFmpegSoftAudioDecoder;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::MuxStage;
using mediaflow::ffmpeg::SoftAudioDecoderConfig;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::hal::AudioStreamParams;
using mediaflow::hal::StreamParams;

// 输出文件只落在系统临时目录，避免污染仓库；析构时删除。
class TempFile {
 public:
  explicit TempFile(std::string_view name) {
    static int counter = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("mediaflow_audio_mux_" + std::to_string(++counter) + "_" + std::string(name));
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  ~TempFile() {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

bool same_bytes(std::span<const std::uint8_t> lhs, std::span<const std::uint8_t> rhs) {
  return lhs.size() == rhs.size() &&
         (lhs.empty() || std::memcmp(lhs.data(), rhs.data(), lhs.size()) == 0);
}

struct LogEntry {
  LogLevel level;
  TraceContext trace;
  std::string message;
};

class RecordingLogger final : public Logger {
 public:
  void log(LogLevel level, const TraceContext& trace, std::string_view message) override {
    entries.push_back(LogEntry{level, trace, std::string(message)});
  }

  std::vector<LogEntry> entries;
};

TokenContext make_context() {
  TokenContext context;
  context.id = 73;
  context.epoch = 9;
  return context;
}

void expect_trace(const LogEntry& entry, const TokenContext& context, std::string_view operation) {
  EXPECT_EQ(entry.level, LogLevel::error);
  EXPECT_EQ(entry.trace.token_id, context.id);
  EXPECT_EQ(entry.trace.epoch, context.epoch);
  EXPECT_EQ(entry.trace.timeline_ts, std::chrono::nanoseconds{0});
  EXPECT_TRUE(entry.message.find(operation) != std::string::npos);
  EXPECT_TRUE(entry.message.find("Invalid argument") != std::string::npos);
}

}  // namespace

TEST(AudioEncoder, EncodesOneSecondSilenceAndDecodes) {
  constexpr std::size_t kSampleRate = 48000;
  constexpr std::size_t kChannels = 2;

  AudioEncoder encoder;
  AudioEncoderConfig config;
  config.sample_rate = kSampleRate;
  config.channel_count = kChannels;
  ASSERT_TRUE(encoder.configure(config).ok());

  auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().sample_rate, kSampleRate);
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_FALSE(params.value().extradata.empty());

  const std::vector<float> silence(kSampleRate * kChannels, 0.0F);
  ASSERT_TRUE(encoder.submit(silence, kSampleRate).ok());
  ASSERT_TRUE(encoder.flush().ok());

  std::vector<EncodedPacket> packets;
  for (;;) {
    auto next = encoder.next_packet();
    if (!next) {
      EXPECT_EQ(next.error(), ErrorCode::container_eof);
      break;
    }
    EXPECT_EQ(next.value().kind, StreamKind::audio);
    EXPECT_TRUE(next.value().owner != nullptr);
    EXPECT_FALSE(next.value().data.empty());
    packets.push_back(std::move(next).value());
  }
  ASSERT_FALSE(packets.empty());

  SoftAudioDecoderConfig decoder_config;
  decoder_config.codec = "aac";
  decoder_config.parameter_sets.push_back(params.value().extradata);
  FFmpegSoftAudioDecoder decoder;
  ASSERT_TRUE(decoder.configure(decoder_config).ok());

  std::size_t decoded_frames = 0;
  for (const EncodedPacket& packet : packets) {
    ASSERT_TRUE(decoder.submit_packet(packet).ok());
    for (;;) {
      auto decoded = mediaflow::core::sync_wait(decoder.retrieve(TokenContext{}));
      if (!decoded) {
        EXPECT_TRUE(decoded.error() == ErrorCode::not_ready ||
                    decoded.error() == ErrorCode::container_eof);
        break;
      }
      const auto& block = decoded.value();
      EXPECT_EQ(block.sample_rate, kSampleRate);
      EXPECT_EQ(block.channel_count, kChannels);
      EXPECT_TRUE(block.samples.valid());
      const float* samples = block.samples.as<float>();
      const std::size_t count = block.channel_count * block.frame_count;
      for (std::size_t index = 0; index < count; ++index) {
        EXPECT_TRUE(std::isfinite(samples[index]));
      }
      decoded_frames += block.frame_count;
    }
  }

  // AAC 编码/解码各可能保留一帧延迟，允许总共四帧的边界差。
  EXPECT_NEAR(static_cast<double>(decoded_frames), static_cast<double>(kSampleRate), 4096.0);
}

TEST(AudioEncoder, StreamParamsRoundTripThroughMux) {
  constexpr std::uint32_t kSampleRate = 44100;
  constexpr std::uint32_t kChannels = 2;
  constexpr std::size_t kFrames = 11025;  // 0.25 秒

  AudioEncoder encoder;
  AudioEncoderConfig config;
  config.sample_rate = kSampleRate;
  config.channel_count = kChannels;
  ASSERT_TRUE(encoder.configure(config).ok());

  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.has_value());
  EXPECT_EQ(params.value().sample_rate, kSampleRate);
  EXPECT_EQ(params.value().channel_count, kChannels);
  EXPECT_FALSE(params.value().extradata.empty());
  EXPECT_TRUE(params.value().frame_duration.count() > 0);

  const std::vector<float> samples(kFrames * kChannels, 0.0F);
  ASSERT_TRUE(encoder.submit(samples, kFrames).ok());
  ASSERT_TRUE(encoder.flush().ok());

  std::vector<EncodedPacket> packets;
  for (;;) {
    auto next = encoder.next_packet();
    if (!next) {
      ASSERT_EQ(next.error(), ErrorCode::container_eof);
      break;
    }
    packets.push_back(std::move(next).value());
  }
  ASSERT_FALSE(packets.empty());

  StreamParams stream;
  stream.kind = StreamKind::audio;
  stream.audio = params.value();

  const TempFile output("roundtrip.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path().string(), "mp4", std::span<const StreamParams>{&stream, 1}).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (EncodedPacket packet : packets) {
    packet.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(packet).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  MediaStreamReader reader;
  const auto reopened = reader.open(output.path().string());
  ASSERT_TRUE(reopened.has_value());
  ASSERT_TRUE(reopened.value().audio_stream_index.has_value());

  const auto& streams = reopened.value().streams;
  const auto audio_it = std::find_if(
      streams.begin(), streams.end(),
      [](const mediaflow::ffmpeg::StreamInfo& info) { return info.kind == StreamKind::audio; });
  ASSERT_TRUE(audio_it != streams.end());

  const auto& audio = audio_it->audio;
  EXPECT_EQ(audio.codec_name, "aac");
  EXPECT_EQ(audio.sample_rate, params.value().sample_rate);
  EXPECT_EQ(audio.channel_count, params.value().channel_count);
  ASSERT_FALSE(audio.parameter_sets.empty());
  EXPECT_TRUE(same_bytes(audio.parameter_sets.front(), params.value().extradata));
  EXPECT_EQ(audio.frame_duration, params.value().frame_duration);
}

TEST(ErrorCode, AudioEncodeCodesAreDistinctAndDocumented) {
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::audio_encode_failed), 301U);
  EXPECT_EQ(static_cast<std::uint16_t>(ErrorCode::audio_encode_config_unsupported), 302U);
  EXPECT_NE(ErrorCode::audio_encode_failed, ErrorCode::audio_failed);
  EXPECT_NE(ErrorCode::audio_encode_config_unsupported, ErrorCode::audio_encode_failed);
  EXPECT_EQ(error_message(ErrorCode::audio_encode_failed),
            std::string_view("audio encode failed"));
  EXPECT_EQ(error_message(ErrorCode::audio_encode_config_unsupported),
            std::string_view("audio encode configuration unsupported"));
}

TEST(AudioEncoder, UnsupportedSampleRateReportsConfigErrorAndTokenTrace) {
  RecordingLogger logger;
  AudioEncoderOptions options;
  options.tracer = TokenTracer(logger, LogLevel::debug);
  AudioEncoder encoder(options);

  AudioEncoderConfig config;
  config.sample_rate = 12345;  // 不在 FFmpeg AAC 支持的采样率集合中。
  const TokenContext context = make_context();
  const auto configured = encoder.configure(config, context);

  ASSERT_FALSE(configured.ok());
  EXPECT_EQ(configured.error(), ErrorCode::audio_encode_config_unsupported);
  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(1));
  expect_trace(logger.entries.front(), context, "avcodec_open2");
}

TEST(AudioEncoder, CorruptedContextReportsEncodeErrorAndTokenTrace) {
  RecordingLogger logger;
  AudioEncoderOptions options;
  options.tracer = TokenTracer(logger, LogLevel::debug);
  AudioEncoder encoder(options);

  const TokenContext context = make_context();
  ASSERT_TRUE(encoder.configure(AudioEncoderConfig{}, context).ok());
  ASSERT_TRUE(logger.entries.empty());
  encoder.corrupt_context_for_test();

  const std::vector<float> samples(2048, 0.0F);
  const auto submitted = encoder.submit(samples, 1024, context);

  ASSERT_FALSE(submitted.ok());
  EXPECT_EQ(submitted.error(), ErrorCode::audio_encode_failed);
  ASSERT_EQ(logger.entries.size(), static_cast<std::size_t>(1));
  expect_trace(logger.entries.front(), context, "av_frame_get_buffer");
}
