// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Logger;
using mediaflow::core::LogLevel;
using mediaflow::core::TokenTracer;
using mediaflow::core::TraceContext;
using mediaflow::ffmpeg::BitstreamFormat;
using mediaflow::ffmpeg::ContainerInfo;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::ReaderOptions;
using mediaflow::ffmpeg::SeekMode;
using mediaflow::ffmpeg::SeekOptions;
using mediaflow::ffmpeg::SeekOutcome;
using mediaflow::ffmpeg::StreamInfo;
using mediaflow::ffmpeg::StreamKind;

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

const StreamInfo* find_stream(const ContainerInfo& info, StreamKind kind) {
  for (const StreamInfo& stream : info.streams) {
    if (stream.kind == kind) {
      return &stream;
    }
  }
  return nullptr;
}

struct ConsumedPrefix {
  std::chrono::nanoseconds latest_video{0};
  std::chrono::nanoseconds latest_audio{0};
  bool ok = true;
};

// 交替消费若干视频/音频包，模拟普通播控的推进方式。
ConsumedPrefix consume_prefix(MediaStreamReader& reader, int pairs) {
  ConsumedPrefix consumed;
  for (int i = 0; i < pairs; ++i) {
    auto video = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!video) {
      consumed.ok = false;
      return consumed;
    }
    consumed.latest_video = video.value().pts;
    auto audio = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
    if (audio.has_value()) {
      consumed.latest_audio = audio.value().pts;
    }
  }
  return consumed;
}

std::chrono::nanoseconds latest_delivered(const ConsumedPrefix& consumed) {
  return std::max(consumed.latest_video, consumed.latest_audio);
}

}  // namespace

TEST(MediaStreamReader, ReadBeforeOpenFailsWithContainerCodes) {
  MediaStreamReader reader;
  auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_FALSE(next.has_value());
  EXPECT_EQ(next.error(), ErrorCode::container_read_failed);

  const auto seek = reader.seek(std::chrono::nanoseconds{0});
  EXPECT_FALSE(seek.ok());
  EXPECT_EQ(seek.error(), ErrorCode::container_seek_failed);

  const auto policy_seek = reader.seek(std::chrono::nanoseconds{0}, SeekOptions{});
  ASSERT_FALSE(policy_seek.has_value());
  EXPECT_EQ(policy_seek.error(), ErrorCode::container_seek_failed);

  // 未打开时 flush 是空操作，不构成失败。
  EXPECT_TRUE(reader.flush().ok());
}

TEST(MediaStreamReader, OpenMissingFileReportsContainerOpenFailedWithReason) {
  RecordingLogger logger;
  ReaderOptions options;
  options.tracer.set_logger(&logger, LogLevel::debug);

  MediaStreamReader reader(options);
  const auto opened = reader.open("mediaflow-no-such-file.mp4");
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), ErrorCode::container_open_failed);
  EXPECT_TRUE(logger.contains("avformat_open_input"));
  EXPECT_TRUE(logger.contains("container:"));

  // 打开失败后不残留部分状态。
  EXPECT_TRUE(reader.info().streams.empty());
  EXPECT_FALSE(reader.info().video_stream_index.has_value());
}

TEST(MediaStreamReader, MalformedFileMapsToOpenFailedWithReason) {
  RecordingLogger logger;
  ReaderOptions options;
  options.tracer.set_logger(&logger, LogLevel::debug);

  const std::filesystem::path garbage =
      std::filesystem::temp_directory_path() / "mediaflow_multi_stream_garbage.mp4";
  {
    std::ofstream out(garbage, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    std::vector<std::uint8_t> bytes(4096);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
      bytes[i] = static_cast<std::uint8_t>((i * 37 + 11) & 0xFF);
    }
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }

  MediaStreamReader reader(options);
  const auto opened = reader.open(garbage.string());
  std::error_code ignored;
  std::filesystem::remove(garbage, ignored);

  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), ErrorCode::container_open_failed);
  EXPECT_TRUE(logger.contains("avformat_"));
}

TEST(MediaStreamReader, OpenReportsVideoAndAudioMetadata) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());
  const ContainerInfo& info = opened.value();

  ASSERT_FALSE(info.streams.empty());
  EXPECT_TRUE(info.duration.count() > 0);

  const StreamInfo* video = find_stream(info, StreamKind::video);
  ASSERT_TRUE(video != nullptr);
  ASSERT_TRUE(info.video_stream_index.has_value());
  EXPECT_EQ(video->stream_index, info.video_stream_index.value());
  EXPECT_TRUE(video->video.width > 0);
  EXPECT_TRUE(video->video.height > 0);
  EXPECT_FALSE(video->video.codec_name.empty());
  // 首个容器矩阵（MP4/MOV/MKV）都在 extradata 中携带参数集。
  EXPECT_FALSE(video->video.parameter_sets.empty());

  const StreamInfo* audio = find_stream(info, StreamKind::audio);
  if (audio == nullptr) {
    std::fprintf(stderr, "    note: media has no audio stream, audio checks skipped\n");
    return;
  }
  ASSERT_TRUE(info.audio_stream_index.has_value());
  EXPECT_EQ(audio->stream_index, info.audio_stream_index.value());
  EXPECT_TRUE(audio->audio.sample_rate > 0);
  EXPECT_TRUE(audio->audio.channel_count > 0);
  EXPECT_FALSE(audio->audio.codec_name.empty());
  // AAC 的 extradata 是 AudioSpecificConfig；MP3 的帧头在码流内，没有附属数据。
  if (audio->audio.codec_name == "aac") {
    EXPECT_FALSE(audio->audio.parameter_sets.empty());
  } else {
    EXPECT_TRUE(audio->audio.parameter_sets.empty());
  }
  EXPECT_TRUE(audio->audio.frame_duration.count() > 0);
}

TEST(MediaStreamReader, VideoPacketsDeclareActualBitstreamFormat) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());
  const DrainResult video = drain(reader, StreamKind::video);
  ASSERT_TRUE(video.eof);
  ASSERT_FALSE(video.packets.empty());

  // 声明必须与首个包的字节布局一致：容器名不足以判断（MKV 也可能存 avcC）。
  const auto data = video.packets.front().data;
  ASSERT_TRUE(data.size() >= 4);
  const bool starts_with_start_code =
      data[0] == 0 && data[1] == 0 &&
      (data[2] == 1 || (data[2] == 0 && data[3] == 1));
  if (video.packets.front().bitstream_format == BitstreamFormat::annexb) {
    EXPECT_TRUE(starts_with_start_code);
  } else {
    EXPECT_FALSE(starts_with_start_code);
  }
}

TEST(MediaStreamReader, PacketsAreSplitByStreamAndKeepFileOrder) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());
  const ContainerInfo& info = opened.value();

  const DrainResult video = drain(reader, StreamKind::video);
  ASSERT_TRUE(video.eof);
  EXPECT_FALSE(video.packets.empty());

  std::size_t key_frames = 0;
  for (std::size_t i = 0; i < video.packets.size(); ++i) {
    const EncodedPacket& packet = video.packets[i];
    EXPECT_EQ(packet.kind, StreamKind::video);
    EXPECT_EQ(packet.stream_index, info.video_stream_index.value());
    EXPECT_FALSE(packet.data.empty());
    EXPECT_TRUE(packet.owner != nullptr);
    // pts 不保证非负：编辑列表裁切与 B 帧预滚都可能让素材时间轴零点之前有包。
    EXPECT_TRUE(packet.bitstream_format ==
                video.packets.front().bitstream_format);
    if (packet.is_key_frame) {
      ++key_frames;
    }
    if (i == 0) {
      EXPECT_EQ(packet.dts.count(), 0);  // 原点归一
    } else {
      // 每流 DTS 严格递增（解码顺序）。
      EXPECT_TRUE(packet.dts > video.packets[i - 1].dts);
    }
  }
  EXPECT_TRUE(key_frames > 0);

  const DrainResult audio = drain(reader, StreamKind::audio);
  ASSERT_TRUE(audio.eof);
  for (std::size_t i = 0; i < audio.packets.size(); ++i) {
    const EncodedPacket& packet = audio.packets[i];
    EXPECT_EQ(packet.kind, StreamKind::audio);
    EXPECT_FALSE(packet.data.empty());
    if (i > 0) {
      EXPECT_TRUE(packet.dts > audio.packets[i - 1].dts);
    }
  }

  // 统计口径：读出的包数不少于消费的包数。
  const auto& stats = reader.stats();
  EXPECT_TRUE(stats.packets_read >= video.packets.size() + audio.packets.size());
  EXPECT_EQ(stats.packets_skipped, static_cast<std::uint64_t>(0));
}

TEST(MediaStreamReader, SmallBudgetBackpressuresInsteadOfGrowingQueues) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  // 参考读数：默认预算下按文件顺序全部读出。
  MediaStreamReader reference;
  ASSERT_TRUE(reference.open(path).has_value());
  // 背压用例需要另一条已订阅但未被消费的流；纯视频素材不适用。
  if (find_stream(reference.info(), StreamKind::audio) == nullptr) {
    return;
  }
  const DrainResult reference_video = drain(reference, StreamKind::video);
  const DrainResult reference_audio = drain(reference, StreamKind::audio);
  ASSERT_TRUE(reference_video.eof);
  ASSERT_TRUE(reference_audio.eof);

  // 极小预算：先持续消费视频，音频积压触达硬上限后视频读取必须返回 not_ready。
  ReaderOptions options;
  options.memory_budget = 1;
  MediaStreamReader reader(options);
  ASSERT_TRUE(reader.open(path).has_value());

  std::vector<EncodedPacket> video;
  bool stalled = false;
  for (;;) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (next) {
      video.push_back(std::move(next).value());
      continue;
    }
    if (next.error() == ErrorCode::not_ready) {
      stalled = true;
      break;
    }
    ASSERT_EQ(next.error(), ErrorCode::container_eof);
    break;
  }
  EXPECT_TRUE(stalled);
  EXPECT_TRUE(reader.stats().budget_overruns > 0);

  // 消费音频积压后视频恢复；两边都不丢包。
  std::vector<EncodedPacket> audio;
  bool video_eof = false;
  for (;;) {
    auto audio_next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
    bool audio_ended = false;
    if (audio_next) {
      audio.push_back(std::move(audio_next).value());
    } else if (audio_next.error() == ErrorCode::container_eof) {
      audio_ended = true;
    } else {
      // 音频也暂时不可前进：本轮先跳过，下一轮再试。
      ASSERT_EQ(audio_next.error(), ErrorCode::not_ready);
    }

    auto video_next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (video_next) {
      video.push_back(std::move(video_next).value());
      continue;
    }
    if (video_next.error() == ErrorCode::container_eof) {
      video_eof = true;
      break;
    }
    ASSERT_EQ(video_next.error(), ErrorCode::not_ready);
    // 音频已读完仍无法前进说明预算把两类流互相卡死，属于契约违例。
    ASSERT_FALSE(audio_ended);
  }

  for (;;) {
    auto audio_next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
    if (!audio_next) {
      break;
    }
    audio.push_back(std::move(audio_next).value());
  }


  EXPECT_TRUE(video_eof);
  EXPECT_EQ(video.size(), reference_video.packets.size());
  EXPECT_EQ(audio.size(), reference_audio.packets.size());
}

TEST(MediaStreamReader, SeekRewindsBothStreamsAndBumpsEpoch) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());
  const ContainerInfo& info = opened.value();
  ASSERT_TRUE(info.duration.count() > 0);

  const DrainResult full_video = drain(reader, StreamKind::video);
  ASSERT_TRUE(full_video.eof);
  const DrainResult full_audio = drain(reader, StreamKind::audio);
  ASSERT_TRUE(full_audio.eof);

  const std::chrono::nanoseconds target = info.duration / 3;
  const std::uint64_t epoch_before = reader.epoch();
  ASSERT_TRUE(reader.seek(target).ok());
  EXPECT_TRUE(reader.epoch() > epoch_before);

  auto first_video = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(first_video.has_value());
  EXPECT_TRUE(first_video.value().pts <= target);
  EXPECT_TRUE(first_video.value().pts < full_video.packets.back().pts);
  EXPECT_TRUE(first_video.value().is_key_frame);

  auto first_audio = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
  ASSERT_TRUE(first_audio.has_value());
  // 音频按包交错，定位落点以视频关键帧为基准，因此允许一个音频帧的偏差；
  // 关键是两路都从目标时间点附近继续，而不是一路留在旧位置。
  std::chrono::nanoseconds audio_frame{40'000'000};
  const StreamInfo* audio_info = find_stream(info, StreamKind::audio);
  if (audio_info != nullptr && audio_info->audio.frame_duration.count() > 0) {
    audio_frame = audio_info->audio.frame_duration;
  }
  // 关键帧可能早于目标，音频起点允许落在从关键帧到目标之间的区间内。
  const std::chrono::nanoseconds keyframe_offset = target - first_video.value().pts;
  const auto audio_offset = first_audio.value().pts - target;
  EXPECT_TRUE(audio_offset <= audio_frame);
  EXPECT_TRUE(audio_offset >= -(keyframe_offset + audio_frame));
  EXPECT_TRUE(first_audio.value().pts < full_audio.packets.back().pts);
}

TEST(MediaStreamReader, FlushDropsQueuedPacketsWithoutRewinding) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  std::vector<EncodedPacket> consumed;
  for (int i = 0; i < 5; ++i) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    ASSERT_TRUE(next.has_value());
    consumed.push_back(std::move(next).value());
  }

  // 取一个音频包会让读取器顺带把中间的若干视频包放进队列。
  auto audio = mediaflow::core::sync_wait(reader.next_packet(StreamKind::audio));
  const bool has_audio = audio.has_value();

  const std::uint64_t epoch_before = reader.epoch();
  ASSERT_TRUE(reader.flush().ok());
  EXPECT_TRUE(reader.epoch() > epoch_before);

  auto next_video = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(next_video.has_value());
  // 已 flush 的队列包不再交付：时间戳继续向前，不回到旧位置。
  EXPECT_TRUE(next_video.value().dts > consumed.back().dts);
  EXPECT_TRUE(next_video.value().pts >= consumed.back().pts);

  if (!has_audio) {
    std::fprintf(stderr, "    note: media has no audio stream\n");
  }
}

TEST(MediaStreamReader, MissingKindReportsEofAndCloseResetsState) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  // 首个矩阵不含字幕流：直接判定为读完，而不是读失败。
  auto subtitle = mediaflow::core::sync_wait(reader.next_packet(StreamKind::subtitle));
  ASSERT_FALSE(subtitle.has_value());
  EXPECT_EQ(subtitle.error(), ErrorCode::container_eof);

  reader.close();
  EXPECT_TRUE(reader.info().streams.empty());
  EXPECT_EQ(reader.epoch(), static_cast<std::uint64_t>(0));

  auto after_close = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_FALSE(after_close.has_value());
  EXPECT_EQ(after_close.error(), ErrorCode::container_read_failed);
}

TEST(MediaStreamReader, ForwardSeekContinuesWithoutEpochBump) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  const ConsumedPrefix consumed = consume_prefix(reader, 5);
  ASSERT_TRUE(consumed.ok);
  const std::chrono::nanoseconds target = latest_delivered(consumed) + std::chrono::milliseconds(100);
  const std::uint64_t epoch_before = reader.epoch();

  SeekOptions options;
  options.mode = SeekMode::forward_ok;
  options.max_forward_span = std::chrono::seconds(10);

  const auto outcome = reader.seek(target, options);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome.value(), SeekOutcome::continued);
  // 普通 seek 也享受续读优化：不跳转、不递增 epoch（下游无需 flush）。
  EXPECT_EQ(reader.epoch(), epoch_before);

  auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(next.has_value());
  EXPECT_TRUE(next.value().pts >= consumed.latest_video);
}

TEST(MediaStreamReader, ForwardSeekBeyondSpanRepositions) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  const ConsumedPrefix consumed = consume_prefix(reader, 5);
  ASSERT_TRUE(consumed.ok);
  const std::chrono::nanoseconds target = latest_delivered(consumed) + std::chrono::milliseconds(100);
  const std::uint64_t epoch_before = reader.epoch();

  SeekOptions options;
  options.mode = SeekMode::forward_ok;
  options.max_forward_span = std::chrono::milliseconds(1);

  const auto outcome = reader.seek(target, options);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome.value(), SeekOutcome::repositioned);
  EXPECT_TRUE(reader.epoch() > epoch_before);

  auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(next.has_value());
  EXPECT_TRUE(next.value().pts <= target);
}

TEST(MediaStreamReader, BackwardSeekAlwaysRepositions) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  const ConsumedPrefix consumed = consume_prefix(reader, 5);
  ASSERT_TRUE(consumed.ok);
  const std::uint64_t epoch_before = reader.epoch();

  SeekOptions options;
  options.mode = SeekMode::forward_ok;
  options.max_forward_span = std::chrono::seconds(10);

  const auto outcome = reader.seek(std::chrono::nanoseconds{0}, options);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome.value(), SeekOutcome::repositioned);
  EXPECT_TRUE(reader.epoch() > epoch_before);
}

TEST(MediaStreamReader, RepositionModeSkipsForwardOptimization) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(path).has_value());

  const ConsumedPrefix consumed = consume_prefix(reader, 5);
  ASSERT_TRUE(consumed.ok);
  const std::chrono::nanoseconds target = latest_delivered(consumed) + std::chrono::milliseconds(100);
  const std::uint64_t epoch_before = reader.epoch();

  // 默认 mode=reposition：即使目标在前方也执行真实跳转。
  const auto outcome = reader.seek(target, SeekOptions{});
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome.value(), SeekOutcome::repositioned);
  EXPECT_TRUE(reader.epoch() > epoch_before);
}

TEST(MediaStreamReader, ForwardSeekAtEofRepositions) {
  const char* path = require_media();
  if (path == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(path);
  ASSERT_TRUE(opened.has_value());
  const std::chrono::nanoseconds duration = opened.value().duration;

  ASSERT_TRUE(drain(reader, StreamKind::video).eof);

  SeekOptions options;
  options.mode = SeekMode::forward_ok;
  options.max_forward_span = std::chrono::seconds(10);

  // 已到文件末尾：不能靠前读续上，必须真实跳转并清除 EOF。
  const auto outcome = reader.seek(duration, options);
  ASSERT_TRUE(outcome.has_value());
  EXPECT_EQ(outcome.value(), SeekOutcome::repositioned);

  auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
  ASSERT_TRUE(next.has_value());
}

TEST(MediaStreamReader, PopulatesVideoKeyframeIndexAndTracksSeekCount) {
  const std::filesystem::path bbb =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests" / "data" / "media-720p" /
      "BigBuckBunny-720p.mp4";
  ASSERT_TRUE(std::filesystem::exists(bbb));

  MediaStreamReader reader;
  ASSERT_TRUE(reader.open(bbb.string()).has_value());
  EXPECT_FALSE(reader.io_interrupted());
  EXPECT_EQ(reader.stats().seek_count, std::uint64_t{0});

  // BigBuckBunny-720p.mp4 有 3 个关键帧（0.000s / 4.167s / 8.333s）。
  const auto& kf = reader.video_keyframes();
  ASSERT_EQ(kf.size(), std::size_t{3});
  const auto k1 = kf.at_or_before(std::chrono::seconds(1));
  const auto k3 = kf.at_or_before(std::chrono::seconds(3));
  const auto k5 = kf.at_or_before(std::chrono::seconds(5));
  ASSERT_TRUE(k1.has_value());
  ASSERT_TRUE(k3.has_value());
  ASSERT_TRUE(k5.has_value());
  EXPECT_EQ(k1->pts, k3->pts);
  EXPECT_TRUE(k5->pts > k3->pts);

  ASSERT_TRUE(reader.seek(std::chrono::seconds(5)).ok());
  EXPECT_EQ(reader.stats().seek_count, std::uint64_t{1});
  EXPECT_FALSE(reader.io_interrupted());
}
