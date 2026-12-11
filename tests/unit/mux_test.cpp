// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Logger;
using mediaflow::core::LogLevel;
using mediaflow::core::TokenTracer;
using mediaflow::core::TraceContext;
using mediaflow::ffmpeg::BitstreamFormat;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::MuxStage;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::hal::AudioStreamParams;
using mediaflow::hal::MuxOptions;
using mediaflow::hal::StreamParams;
using mediaflow::hal::VideoCodec;
using mediaflow::hal::VideoStreamParams;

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

  bool contains(std::string_view needle) const {
    for (const LogEntry& entry : entries) {
      if (entry.message.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

  std::vector<LogEntry> entries;
};

// 测试素材不入库：未设置 MEDIAFLOW_TEST_MEDIA 时整组跳过并打印原因。
const char* require_media() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return nullptr;
  }
  return path;
}

// 输出文件只落在临时目录，避免污染仓库；每个用例单独命名。
std::filesystem::path temp_output(std::string_view name) {
  static int counter = 0;
  ++counter;
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("mediaflow_mux_" + std::to_string(counter) + "_" + std::string(name));
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return path;
}

struct TempFile {
  explicit TempFile(std::string_view name) : path(temp_output(name)) {}
  ~TempFile() {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }
  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  std::filesystem::path path;
};

StreamParams video_stream(std::uint32_t width = 320, std::uint32_t height = 240) {
  StreamParams params;
  params.kind = StreamKind::video;
  params.video.codec = VideoCodec::h264;
  params.video.width = width;
  params.video.height = height;
  params.video.frame_duration = std::chrono::nanoseconds{33'333'333};
  return params;
}

StreamParams audio_stream(std::uint32_t sample_rate = 48'000, std::uint32_t channels = 2) {
  StreamParams params;
  params.kind = StreamKind::audio;
  params.audio.codec = mediaflow::hal::AudioCodec::aac;
  params.audio.sample_rate = sample_rate;
  params.audio.channel_count = channels;
  params.audio.frame_duration = std::chrono::nanoseconds{21'333'333};
  return params;
}

EncodedPacket copy_with_pts(const EncodedPacket& source, std::chrono::nanoseconds pts) {
  EncodedPacket packet = source;
  packet.pts = pts;
  packet.dts = pts;  // 用例只校验封装器的序约束，不引入 B 帧重排
  return packet;
}

struct DrainResult {
  std::vector<EncodedPacket> packets;
  ErrorCode error = ErrorCode::none;
  bool eof = false;
};

DrainResult drain(MediaStreamReader& reader, StreamKind kind, std::size_t limit = 200000) {
  DrainResult result;
  for (std::size_t i = 0; i < limit; ++i) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(kind));
    if (!next) {
      result.error = next.error();
      result.eof = result.error == ErrorCode::container_eof;
      return result;
    }
    result.packets.push_back(std::move(next).value());
  }
  result.error = ErrorCode::container_read_failed;  // 上限只是防止用例挂死
  return result;
}

bool same_bytes(std::span<const std::uint8_t> lhs, std::span<const std::uint8_t> rhs) {
  return lhs.size() == rhs.size() &&
         (lhs.empty() || std::memcmp(lhs.data(), rhs.data(), lhs.size()) == 0);
}

// 从素材的流信息构造封装参数；parameter_sets 的生命周期由读取器保证。
VideoStreamParams video_params_from(const mediaflow::ffmpeg::StreamInfo& info,
                                    std::chrono::nanoseconds frame_duration) {
  VideoStreamParams params;
  params.codec = info.video.codec_name == "hevc" ? VideoCodec::hevc : VideoCodec::h264;
  params.width = info.video.width;
  params.height = info.video.height;
  params.frame_duration = frame_duration;
  params.parameter_sets = info.video.parameter_sets;
  return params;
}

AudioStreamParams audio_params_from(const mediaflow::ffmpeg::StreamInfo& info) {
  AudioStreamParams params;
  params.codec = info.audio.codec_name == "mp3" ? mediaflow::hal::AudioCodec::mp3
                                                : mediaflow::hal::AudioCodec::aac;
  params.sample_rate = info.audio.sample_rate;
  params.channel_count = info.audio.channel_count;
  if (!info.audio.parameter_sets.empty()) {
    params.extradata = info.audio.parameter_sets.front();
  }
  params.frame_duration = info.audio.frame_duration;
  return params;
}

std::chrono::nanoseconds video_frame_duration(const std::vector<EncodedPacket>& packets) {
  if (packets.size() >= 2) {
    const auto delta = packets[1].pts - packets[0].pts;
    if (delta.count() > 0) {
      return delta;
    }
  }
  return std::chrono::nanoseconds{33'333'333};
}

}  // namespace

TEST(MuxStage, OpenRejectsInvalidParameters) {
  MuxStage mux;
  const TempFile output("invalid.mp4");

  EXPECT_EQ(mux.open(output.path.string(), "mp4", {}).error(), ErrorCode::invalid_argument);

  std::vector<StreamParams> zero_size{video_stream(0, 240)};
  EXPECT_EQ(mux.open(output.path.string(), "mp4", zero_size).error(),
            ErrorCode::invalid_argument);

  std::vector<StreamParams> zero_rate{audio_stream(0, 2)};
  EXPECT_EQ(mux.open(output.path.string(), "mp4", zero_rate).error(),
            ErrorCode::invalid_argument);

  std::vector<StreamParams> too_many_channels{audio_stream(48'000, 9)};
  EXPECT_EQ(mux.open(output.path.string(), "mp4", too_many_channels).error(),
            ErrorCode::invalid_argument);

  StreamParams subtitle;
  subtitle.kind = StreamKind::subtitle;
  std::vector<StreamParams> unsupported_kind{subtitle};
  EXPECT_EQ(mux.open(output.path.string(), "mp4", unsupported_kind).error(),
            ErrorCode::invalid_argument);

  StreamParams av1 = video_stream();
  av1.video.codec = VideoCodec::av1;
  std::vector<StreamParams> av1_stream{av1};
  EXPECT_EQ(mux.open(output.path.string(), "mp4", av1_stream).error(),
            ErrorCode::unsupported_format);

  // 未知容器名：由容器库拒绝，映射为参数错误且不残留已打开状态。
  std::vector<StreamParams> valid{video_stream()};
  EXPECT_EQ(mux.open(output.path.string(), "mediaflow-no-such-format", valid).error(),
            ErrorCode::invalid_argument);
  EXPECT_FALSE(mux.opened());

  ASSERT_TRUE(mux.open(output.path.string(), "mp4", valid).ok());
  EXPECT_TRUE(mux.opened());
  // 同一实例重复 open 必须先 close。
  EXPECT_EQ(mux.open(output.path.string(), "mp4", valid).error(),
            ErrorCode::invalid_argument);
}

TEST(MuxStage, PacketsRequireOpenAndHeader) {
  MuxStage mux;
  EncodedPacket packet;
  packet.kind = StreamKind::video;
  packet.stream_index = 0;
  packet.pts = std::chrono::milliseconds(0);
  packet.dts = packet.pts;
  packet.bitstream_format = BitstreamFormat::annexb;

  // 未 open：不产生任何输出。
  EXPECT_EQ(mux.submit_packet(packet).error(), ErrorCode::container_write_failed);
  EXPECT_EQ(mux.write_header().error(), ErrorCode::not_ready);
  EXPECT_EQ(mux.write_trailer().error(), ErrorCode::not_ready);

  const TempFile output("header.mp4");
  std::vector<StreamParams> streams{video_stream()};
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  EXPECT_TRUE(mux.opened());
  EXPECT_FALSE(mux.header_written());

  // 已 open 但未写文件头：按规范返回容器写入失败，且不产生部分输出。
  EXPECT_EQ(mux.submit_packet(packet).error(), ErrorCode::container_write_failed);
  EXPECT_FALSE(mux.header_written());
  EXPECT_EQ(std::filesystem::file_size(output.path), 0U);
  EXPECT_EQ(mux.write_trailer().error(), ErrorCode::not_ready);
}

TEST(MuxStage, CloseIsIdempotentAndAllowsReopen) {
  const TempFile output("reopen.mp4");
  std::vector<StreamParams> streams{video_stream()};
  {
    MuxStage mux;
    ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
    mux.close();
    mux.close();  // 幂等
    EXPECT_FALSE(mux.opened());

    ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
    EXPECT_TRUE(mux.opened());
  }
  // 析构时仍未写头：不得崩溃，也不残留打开的文件。
  EXPECT_TRUE(std::filesystem::exists(output.path));
}

TEST(MuxStage, RoundTripMp4PreservesStreamsAndPackets) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const mediaflow::ffmpeg::ContainerInfo& info = opened.value();
  ASSERT_TRUE(info.video_stream_index.has_value());

  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_FALSE(source_video.packets.empty());
  const DrainResult source_audio = drain(source, StreamKind::audio);
  ASSERT_TRUE(source_audio.eof);

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(info.streams[0], video_frame_duration(source_video.packets));
  streams.push_back(video);

  bool has_audio = false;
  for (const auto& stream : info.streams) {
    if (stream.kind != StreamKind::audio) {
      continue;
    }
    StreamParams audio;
    audio.kind = StreamKind::audio;
    audio.audio = audio_params_from(stream);
    streams.push_back(audio);
    has_audio = true;
    break;
  }

  const TempFile output("roundtrip.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());
  EXPECT_TRUE(mux.header_written());
  // 文件头只写一次。
  EXPECT_EQ(mux.write_header().error(), ErrorCode::invalid_argument);

  for (const EncodedPacket& packet : source_video.packets) {
    EncodedPacket remapped = packet;
    remapped.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(remapped).ok());
  }
  if (has_audio) {
    for (const EncodedPacket& packet : source_audio.packets) {
      EncodedPacket remapped = packet;
      remapped.stream_index = 1;
      ASSERT_TRUE(mux.submit_packet(remapped).ok());
    }
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  EXPECT_TRUE(mux.trailer_written());
  // 文件尾只写一次，且之后不再接受包。
  EXPECT_EQ(mux.write_trailer().error(), ErrorCode::invalid_argument);
  EXPECT_EQ(mux.submit_packet(
                copy_with_pts(source_video.packets.front(), std::chrono::milliseconds(0)))
                .error(),
            ErrorCode::invalid_argument);

  MediaStreamReader result;
  const auto reopened = result.open(output.path.string());
  ASSERT_TRUE(reopened.has_value());
  const DrainResult result_video = drain(result, StreamKind::video);
  ASSERT_TRUE(result_video.eof);
  EXPECT_EQ(result_video.packets.size(), source_video.packets.size());
  EXPECT_EQ(reopened.value().streams[0].video.width, info.streams[0].video.width);
  EXPECT_EQ(reopened.value().streams[0].video.height, info.streams[0].video.height);
  for (std::size_t i = 1; i < result_video.packets.size(); ++i) {
    EXPECT_TRUE(result_video.packets[i].pts > result_video.packets[i - 1].pts);
  }

  if (has_audio) {
    const DrainResult result_audio = drain(result, StreamKind::audio);
    ASSERT_TRUE(result_audio.eof);
    EXPECT_EQ(result_audio.packets.size(), source_audio.packets.size());
    // 音频包不做比特流转换：字节与输入一致。
    const std::size_t count = std::min(result_audio.packets.size(), source_audio.packets.size());
    for (std::size_t i = 0; i < count; ++i) {
      ASSERT_TRUE(same_bytes(result_audio.packets[i].data, source_audio.packets[i].data));
    }
  }
}

TEST(MuxStage, RoundTripMatroskaPreservesPacketCounts) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const mediaflow::ffmpeg::ContainerInfo& info = opened.value();

  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_FALSE(source_video.packets.empty());

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(info.streams[0], video_frame_duration(source_video.packets));
  streams.push_back(video);

  const TempFile output("roundtrip.mkv");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "matroska", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& packet : source_video.packets) {
    EncodedPacket remapped = packet;
    remapped.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(remapped).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());

  MediaStreamReader result;
  ASSERT_TRUE(result.open(output.path.string()).has_value());
  const DrainResult result_video = drain(result, StreamKind::video);
  ASSERT_TRUE(result_video.eof);
  EXPECT_EQ(result_video.packets.size(), source_video.packets.size());
  // MKV 存的是 avcC：读取器必须按 extradata 实际内容判断，而不是按容器名。
  ASSERT_FALSE(result_video.packets.empty());
  EXPECT_TRUE(result_video.packets.front().bitstream_format == BitstreamFormat::avcc);
}

TEST(MuxStage, PerStreamOrderingRejectsOutOfOrderAndDuplicates) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_TRUE(source_video.packets.size() >= 2);

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);

  const TempFile output("ordering.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());

  const EncodedPacket& sample = source_video.packets.front();
  EXPECT_TRUE(mux.submit_packet(copy_with_pts(sample, std::chrono::milliseconds(100))).ok());
  // 同流回退：拒绝，且不改变已接受的最大 pts。
  EXPECT_EQ(mux.submit_packet(copy_with_pts(sample, std::chrono::milliseconds(80))).error(),
            ErrorCode::mux_pts_not_monotonic);
  EXPECT_TRUE(mux.submit_packet(copy_with_pts(sample, std::chrono::milliseconds(120))).ok());
  // 相同 pts 重复提交同样拒绝。
  EXPECT_EQ(mux.submit_packet(copy_with_pts(sample, std::chrono::milliseconds(120))).error(),
            ErrorCode::mux_pts_not_monotonic);
  // 拒绝后仍可继续写入。
  EXPECT_TRUE(mux.submit_packet(copy_with_pts(sample, std::chrono::milliseconds(160))).ok());
  EXPECT_TRUE(mux.write_trailer().ok());
}

TEST(MuxStage, CrossStreamSameTimestampIsAccepted) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  const DrainResult source_audio = drain(source, StreamKind::audio);
  ASSERT_TRUE(source_audio.eof);
  if (source_audio.packets.empty()) {
    std::fprintf(stderr, "    note: media has no audio stream, cross-stream check skipped\n");
    return;
  }

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);
  StreamParams audio;
  audio.kind = StreamKind::audio;
  audio.audio = audio_params_from(opened.value().streams[1]);
  streams.push_back(audio);

  const TempFile output("cross_stream.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());

  EncodedPacket video_packet = copy_with_pts(source_video.packets.front(), std::chrono::milliseconds(0));
  video_packet.stream_index = 0;
  EncodedPacket audio_packet = copy_with_pts(source_audio.packets.front(), std::chrono::milliseconds(0));
  audio_packet.stream_index = 1;
  // 跨流不要求全局有序：同一时间戳合法。
  EXPECT_TRUE(mux.submit_packet(audio_packet).ok());
  EXPECT_TRUE(mux.submit_packet(video_packet).ok());

  video_packet = copy_with_pts(source_video.packets.front(), std::chrono::milliseconds(40));
  video_packet.stream_index = 0;
  audio_packet = copy_with_pts(source_audio.packets.front(), std::chrono::milliseconds(40));
  audio_packet.stream_index = 1;
  EXPECT_TRUE(mux.submit_packet(video_packet).ok());
  EXPECT_TRUE(mux.submit_packet(audio_packet).ok());
  EXPECT_TRUE(mux.write_trailer().ok());
}

TEST(MuxStage, InterleaveModesProduceSamePacketCounts) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  const DrainResult source_audio = drain(source, StreamKind::audio);
  ASSERT_TRUE(source_audio.eof);
  if (source_audio.packets.empty()) {
    std::fprintf(stderr, "    note: media has no audio stream, interleave check skipped\n");
    return;
  }

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);
  StreamParams audio;
  audio.kind = StreamKind::audio;
  audio.audio = audio_params_from(opened.value().streams[1]);
  streams.push_back(audio);

  const std::size_t video_count = std::min<std::size_t>(source_video.packets.size(), 12);
  const std::size_t audio_count = std::min<std::size_t>(source_audio.packets.size(), 12);

  struct ModeResult {
    std::size_t video_packets = 0;
    std::size_t audio_packets = 0;
    bool ok = false;
  };

  auto write_and_read = [&](bool interleave) {
    const TempFile output(interleave ? "interleaved.mp4" : "grouped.mp4");
    MuxStage mux;
    MuxOptions options;
    options.interleave = interleave;
    ModeResult result;
    if (!mux.open(output.path.string(), "mp4", streams, options).ok()) {
      return result;
    }
    if (!mux.write_header().ok()) {
      return result;
    }
    if (interleave) {
      const std::size_t total = video_count + audio_count;
      std::size_t video_index = 0;
      std::size_t audio_index = 0;
      for (std::size_t i = 0; i < total; ++i) {
        const bool take_video =
            audio_index >= audio_count || (video_index < video_count && i % 2 == 0);
        EncodedPacket packet;
        if (take_video) {
          packet = source_video.packets[video_index++];
          packet.stream_index = 0;
        } else {
          packet = source_audio.packets[audio_index++];
          packet.stream_index = 1;
        }
        if (!mux.submit_packet(packet).ok()) {
          return result;
        }
      }
    } else {
      // 非交错：按流分组写出，顺序由调用方负责。
      for (std::size_t i = 0; i < video_count; ++i) {
        EncodedPacket packet = source_video.packets[i];
        packet.stream_index = 0;
        if (!mux.submit_packet(packet).ok()) {
          return result;
        }
      }
      for (std::size_t i = 0; i < audio_count; ++i) {
        EncodedPacket packet = source_audio.packets[i];
        packet.stream_index = 1;
        if (!mux.submit_packet(packet).ok()) {
          return result;
        }
      }
    }
    if (!mux.write_trailer().ok()) {
      return result;
    }

    MediaStreamReader reader;
    if (!reader.open(output.path.string()).has_value()) {
      return result;
    }
    result.video_packets = drain(reader, StreamKind::video).packets.size();
    result.audio_packets = drain(reader, StreamKind::audio).packets.size();
    result.ok = true;
    return result;
  };

  const ModeResult interleaved = write_and_read(true);
  ASSERT_TRUE(interleaved.ok);
  const ModeResult grouped = write_and_read(false);
  ASSERT_TRUE(grouped.ok);

  EXPECT_EQ(interleaved.video_packets, video_count);
  EXPECT_EQ(interleaved.audio_packets, audio_count);
  EXPECT_EQ(grouped.video_packets, video_count);
  EXPECT_EQ(grouped.audio_packets, audio_count);
}

TEST(MuxStage, TrailerFlushMakesFileReadableBeforeClose) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_FALSE(source_video.packets.empty());
  const std::size_t written = std::min<std::size_t>(source_video.packets.size(), 5);

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);

  const TempFile output("flush.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (std::size_t i = 0; i < written; ++i) {
    EncodedPacket packet = source_video.packets[i];
    packet.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(packet).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());

  // 不调用 close：文件尾已落盘，另一个读取器应能完整读回。
  {
    MediaStreamReader result;
    ASSERT_TRUE(result.open(output.path.string()).has_value());
    const DrainResult result_video = drain(result, StreamKind::video);
    ASSERT_TRUE(result_video.eof);
    EXPECT_EQ(result_video.packets.size(), written);
  }
  mux.close();
  EXPECT_FALSE(mux.opened());
}

TEST(MuxStage, MixedBitstreamFormatsAreRejected) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_TRUE(source_video.packets.size() >= 2);

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);

  const TempFile output("mixed.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());

  EncodedPacket first = source_video.packets[0];
  first.stream_index = 0;
  ASSERT_TRUE(mux.submit_packet(first).ok());

  EncodedPacket second = source_video.packets[1];
  second.stream_index = 0;
  second.bitstream_format = first.bitstream_format == BitstreamFormat::avcc
                                ? BitstreamFormat::annexb
                                : BitstreamFormat::avcc;
  EXPECT_EQ(mux.submit_packet(second).error(), ErrorCode::invalid_argument);
}

TEST(MuxStage, RejectsMalformedLengthPrefixedVideo) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_FALSE(source_video.packets.empty());
  if (source_video.packets.front().bitstream_format != BitstreamFormat::avcc) {
    std::fprintf(stderr, "    note: media is not length-prefixed, malformed check skipped\n");
    return;
  }

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(opened.value().streams[0],
                                  video_frame_duration(source_video.packets));
  streams.push_back(video);

  const TempFile output("malformed.mp4");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "mp4", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());

  // 长度前缀声明与实际数据不符：拒绝该包，且不写半包数据。
  const std::vector<std::uint8_t> malformed{0xFF, 0xFF, 0xFF, 0xFF, 0x00};
  EncodedPacket bad = source_video.packets.front();
  bad.stream_index = 0;
  bad.data = std::span<const std::uint8_t>(malformed.data(), malformed.size());
  bad.bitstream_format = BitstreamFormat::avcc;
  bad.pts = std::chrono::milliseconds(0);
  bad.dts = bad.pts;
  EXPECT_EQ(mux.submit_packet(bad).error(), ErrorCode::invalid_argument);

  // 拒绝后仍可继续写入合法包。
  EncodedPacket good = source_video.packets.front();
  good.stream_index = 0;
  ASSERT_TRUE(mux.submit_packet(good).ok());
  ASSERT_TRUE(mux.write_trailer().ok());

  MediaStreamReader result;
  ASSERT_TRUE(result.open(output.path.string()).has_value());
  EXPECT_EQ(drain(result, StreamKind::video).packets.size(), 1U);
}

TEST(MuxStage, ReaderToMuxToReaderPreservesPacketTimeline) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader source;
  const auto opened = source.open(path);
  ASSERT_TRUE(opened.has_value());
  const mediaflow::ffmpeg::ContainerInfo& info = opened.value();

  const mediaflow::ffmpeg::StreamInfo* video_info = nullptr;
  const mediaflow::ffmpeg::StreamInfo* audio_info = nullptr;
  for (const mediaflow::ffmpeg::StreamInfo& stream : info.streams) {
    if (stream.kind == StreamKind::video && video_info == nullptr) {
      video_info = &stream;
    }
    if (stream.kind == StreamKind::audio && audio_info == nullptr) {
      audio_info = &stream;
    }
  }
  ASSERT_TRUE(video_info != nullptr);
  // 音频直通只覆盖封装器支持的编码；其他编码走纯视频直通。
  const bool has_audio =
      audio_info != nullptr && (audio_info->audio.codec_name == "aac" ||
                                audio_info->audio.codec_name == "mp3");

  const DrainResult source_video = drain(source, StreamKind::video);
  ASSERT_TRUE(source_video.eof);
  ASSERT_FALSE(source_video.packets.empty());
  DrainResult source_audio;
  if (has_audio) {
    source_audio = drain(source, StreamKind::audio);
    ASSERT_TRUE(source_audio.eof);
  }

  // 直通的前提是素材本身按显示顺序排列；封装器不接受同流 pts 回退。
  for (std::size_t i = 1; i < source_video.packets.size(); ++i) {
    ASSERT_TRUE(source_video.packets[i].pts > source_video.packets[i - 1].pts);
  }
  if (has_audio) {
    for (std::size_t i = 1; i < source_audio.packets.size(); ++i) {
      ASSERT_TRUE(source_audio.packets[i].pts > source_audio.packets[i - 1].pts);
    }
  }

  std::vector<StreamParams> streams;
  StreamParams video;
  video.kind = StreamKind::video;
  video.video = video_params_from(*video_info, video_frame_duration(source_video.packets));
  streams.push_back(video);
  if (has_audio) {
    StreamParams audio;
    audio.kind = StreamKind::audio;
    audio.audio = audio_params_from(*audio_info);
    streams.push_back(audio);
  }

  const TempFile output("pipeline.mkv");
  MuxStage mux;
  ASSERT_TRUE(mux.open(output.path.string(), "matroska", streams).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& packet : source_video.packets) {
    EncodedPacket remapped = packet;
    remapped.stream_index = 0;
    ASSERT_TRUE(mux.submit_packet(remapped).ok());
  }
  if (has_audio) {
    for (const EncodedPacket& packet : source_audio.packets) {
      EncodedPacket remapped = packet;
      remapped.stream_index = 1;
      ASSERT_TRUE(mux.submit_packet(remapped).ok());
    }
  }
  ASSERT_TRUE(mux.write_trailer().ok());

  MediaStreamReader result;
  ASSERT_TRUE(result.open(output.path.string()).has_value());
  const DrainResult result_video = drain(result, StreamKind::video);
  ASSERT_TRUE(result_video.eof);
  ASSERT_EQ(result_video.packets.size(), source_video.packets.size());
  for (std::size_t i = 1; i < result_video.packets.size(); ++i) {
    EXPECT_TRUE(result_video.packets[i].pts > result_video.packets[i - 1].pts);
    EXPECT_TRUE(result_video.packets[i].dts > result_video.packets[i - 1].dts);
  }
  if (has_audio) {
    const DrainResult result_audio = drain(result, StreamKind::audio);
    ASSERT_TRUE(result_audio.eof);
    ASSERT_EQ(result_audio.packets.size(), source_audio.packets.size());
    for (std::size_t i = 1; i < result_audio.packets.size(); ++i) {
      EXPECT_TRUE(result_audio.packets[i].pts > result_audio.packets[i - 1].pts);
      EXPECT_TRUE(result_audio.packets[i].dts > result_audio.packets[i - 1].dts);
    }
  }
}
