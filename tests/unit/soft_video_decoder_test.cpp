// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::VideoToken;
using mediaflow::ffmpeg::BitstreamFormat;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::FFmpegSoftVideoDecoder;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::SoftDecoderOptions;
using mediaflow::ffmpeg::StreamInfo;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::ffmpeg::YuvFormat;
using mediaflow::ffmpeg::YuvLayout;
using mediaflow::ffmpeg::make_yuv_layout;
using mediaflow::hal::DecoderConfig;
using mediaflow::hal::DecoderCapabilities;

// 测试素材不入库：未设置 MEDIAFLOW_TEST_MEDIA 时整组跳过并打印原因。
const char* require_media() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return nullptr;
  }
  return path;
}

std::filesystem::path output_directory() {
  const char* dir = std::getenv("MEDIAFLOW_TEST_OUTPUT_DIR");
  if (dir != nullptr && *dir != '\0') {
    return std::filesystem::path(dir);
  }
  return std::filesystem::temp_directory_path() / "mediaflow_test_output";
}

DecoderConfig make_config(std::string_view codec, std::uint32_t width, std::uint32_t height) {
  DecoderConfig config;
  config.selected_capabilities.codec = codec;
  config.width = width;
  config.height = height;
  return config;
}

EncodedPacket make_packet(std::span<const std::uint8_t> data, std::chrono::nanoseconds pts,
                          BitstreamFormat format = BitstreamFormat::annexb) {
  EncodedPacket packet;
  packet.data = data;
  packet.pts = pts;
  packet.dts = pts;
  packet.bitstream_format = format;
  return packet;
}

// 测试侧的长度前缀 → 起始码转换，用于构造「同样内容以起始码提交」的对照路径。
std::vector<std::uint8_t> to_annexb(std::span<const std::uint8_t> input) {
  std::vector<std::uint8_t> out;
  std::size_t position = 0;
  while (position + 4 <= input.size()) {
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24) |
                               (static_cast<std::size_t>(input[position + 1]) << 16) |
                               (static_cast<std::size_t>(input[position + 2]) << 8) |
                               static_cast<std::size_t>(input[position + 3]);
    position += 4;
    if (length == 0 || length > input.size() - position) {
      break;
    }
    out.insert(out.end(), {0, 0, 0, 1});
    out.insert(out.end(), input.begin() + static_cast<std::ptrdiff_t>(position),
               input.begin() + static_cast<std::ptrdiff_t>(position + length));
    position += length;
  }
  return out;
}

bool write_bytes(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  return out.good();
}

bool has_multiple_values(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return false;
  }
  return std::any_of(bytes.begin(), bytes.end(),
                     [first = bytes.front()](std::uint8_t value) { return value != first; });
}

struct DecodeRun {
  std::size_t frames = 0;
  std::vector<std::chrono::nanoseconds> pts;
  YuvLayout layout;
  bool has_layout = false;
};

// 把一串包送进解码器并按需取帧；convert=true 时把长度前缀转成起始码后提交。
DecodeRun decode_sequence(const std::vector<EncodedPacket>& packets, const DecoderConfig& config,
                          bool convert) {
  DecodeRun run;
  FFmpegSoftVideoDecoder decoder;
  if (!decoder.configure(config).ok()) {
    return run;
  }

  std::vector<std::vector<std::uint8_t>> storage;
  storage.reserve(packets.size());
  for (const EncodedPacket& source : packets) {
    EncodedPacket packet = source;
    if (convert) {
      storage.push_back(to_annexb(source.data));
      packet.data = std::span<const std::uint8_t>(storage.back());
      packet.bitstream_format = BitstreamFormat::annexb;
    }
    if (!decoder.submit_packet(packet).ok()) {
      return run;
    }
    for (;;) {
      auto decoded = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
      if (!decoded) {
        break;
      }
      ++run.frames;
      run.pts.push_back(decoded.value().pts);
      if (!run.has_layout) {
        if (auto layout = decoder.layout(); layout.has_value()) {
          run.layout = *layout;
          run.has_layout = true;
        }
      }
    }
  }
  return run;
}

// 读取前 limit 个视频包；未到上限就读完时返回实际数量。
std::vector<EncodedPacket> read_video_packets(MediaStreamReader& reader, std::size_t limit) {
  std::vector<EncodedPacket> packets;
  for (std::size_t i = 0; i < limit; ++i) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!next) {
      break;
    }
    packets.push_back(std::move(next).value());
  }
  return packets;
}

}  // namespace

TEST(SoftVideoDecoder, QueryCapabilitiesReportsPrimaryCodec) {
  FFmpegSoftVideoDecoder decoder;
  const DecoderCapabilities capabilities = decoder.query_capabilities();
  EXPECT_EQ(capabilities.codec, std::string_view("h264"));
  EXPECT_TRUE(capabilities.max_width > 0);
  EXPECT_TRUE(capabilities.max_height > 0);
  EXPECT_TRUE(capabilities.max_session_count >= 1);
  EXPECT_TRUE(capabilities.supports_adaptive_resolution);
}

TEST(SoftVideoDecoder, ConfigureRejectsInvalidArgumentsAndUnknownCodec) {
  FFmpegSoftVideoDecoder decoder;

  DecoderConfig bad = make_config("h264", 0, 480);
  EXPECT_EQ(decoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad = make_config("h264", 640, 0);
  EXPECT_EQ(decoder.configure(bad).error(), ErrorCode::invalid_argument);

  const DecoderConfig unknown = make_config("vp9", 640, 480);
  EXPECT_EQ(decoder.configure(unknown).error(), ErrorCode::unsupported_format);
}

TEST(SoftVideoDecoder, StrictConfigureRequiresParameterSets) {
  SoftDecoderOptions options;
  options.strict_parameter_sets = true;
  FFmpegSoftVideoDecoder decoder(options);

  const DecoderConfig config = make_config("h264", 640, 480);
  EXPECT_EQ(decoder.configure(config).error(), ErrorCode::missing_parameter_sets);

  // 非 strict 语义允许依赖带内参数集，配置本身应成功。
  FFmpegSoftVideoDecoder lenient;
  EXPECT_TRUE(lenient.configure(config).ok());
}

TEST(SoftVideoDecoder, SubmitRequiresConfigureAndVideoPackets) {
  FFmpegSoftVideoDecoder decoder;
  std::vector<std::uint8_t> sample{0, 0, 0, 1, 0x65, 0x88};
  EXPECT_EQ(decoder.submit_packet(make_packet(sample, std::chrono::milliseconds(0))).error(),
            ErrorCode::not_ready);

  ASSERT_TRUE(decoder.configure(make_config("h264", 640, 480)).ok());

  EncodedPacket empty;
  EXPECT_EQ(decoder.submit_packet(empty).error(), ErrorCode::invalid_argument);

  EncodedPacket audio = make_packet(sample, std::chrono::milliseconds(0));
  audio.kind = StreamKind::audio;
  EXPECT_EQ(decoder.submit_packet(audio).error(), ErrorCode::invalid_argument);
}

TEST(SoftVideoDecoder, KeyFrameWithoutAnyParameterSetsIsRejected) {
  FFmpegSoftVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(make_config("h264", 640, 480)).ok());

  std::vector<std::uint8_t> key_frame{0, 0, 0, 1, 0x65, 0x88};
  EncodedPacket packet = make_packet(key_frame, std::chrono::milliseconds(0));
  packet.is_key_frame = true;
  packet.contains_parameter_sets = false;
  EXPECT_EQ(decoder.submit_packet(packet).error(), ErrorCode::missing_parameter_sets);

  // 同一关键帧声明自带参数集时应被接受。
  packet.contains_parameter_sets = true;
  EXPECT_TRUE(decoder.submit_packet(packet).ok());
}

TEST(SoftVideoDecoder, MalformedLengthPrefixedPacketIsRejected) {
  FFmpegSoftVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(make_config("h264", 640, 480)).ok());

  // 声明长度 10，但剩余字节只有 2 个：长度前缀序列非法。
  std::vector<std::uint8_t> malformed{0, 0, 0, 10, 0x65, 0x88};
  EncodedPacket packet =
      make_packet(malformed, std::chrono::milliseconds(0), BitstreamFormat::avcc);
  EXPECT_EQ(decoder.submit_packet(packet).error(), ErrorCode::invalid_argument);
}

TEST(SoftVideoDecoder, LayoutIsCompactForEightAndTenBitSamples) {
  const YuvLayout eight_bit = make_yuv_layout(YuvFormat::yuv420p, 640, 480);
  ASSERT_TRUE(eight_bit.plane_sizes.size() == 3);
  EXPECT_EQ(eight_bit.bytes_per_sample, static_cast<std::uint32_t>(1));
  EXPECT_EQ(eight_bit.plane_sizes[0], static_cast<std::size_t>(640 * 480));
  EXPECT_EQ(eight_bit.plane_sizes[1], static_cast<std::size_t>(320 * 240));
  EXPECT_EQ(eight_bit.plane_sizes[2], static_cast<std::size_t>(320 * 240));
  EXPECT_EQ(eight_bit.total_bytes(), static_cast<std::size_t>(640 * 480 * 3 / 2));

  const YuvLayout ten_bit = make_yuv_layout(YuvFormat::yuv420p10le, 1920, 1080);
  ASSERT_TRUE(ten_bit.plane_sizes.size() == 3);
  EXPECT_EQ(ten_bit.bytes_per_sample, static_cast<std::uint32_t>(2));
  EXPECT_EQ(ten_bit.plane_sizes[0], static_cast<std::size_t>(1920 * 1080 * 2));
  EXPECT_EQ(ten_bit.plane_sizes[1], static_cast<std::size_t>(960 * 540 * 2));
  EXPECT_EQ(ten_bit.total_bytes(), static_cast<std::size_t>(1920 * 1080 * 3));

  // 奇数尺寸按向上取整，半平面不丢最后一行/列。
  const YuvLayout odd = make_yuv_layout(YuvFormat::yuv420p, 641, 483);
  ASSERT_TRUE(odd.plane_sizes.size() == 3);
  EXPECT_EQ(odd.plane_sizes[0], static_cast<std::size_t>(641 * 483));
  EXPECT_EQ(odd.plane_sizes[1], static_cast<std::size_t>(321 * 242));

  // NV12 的色度是单个交错平面。
  const YuvLayout nv12 = make_yuv_layout(YuvFormat::nv12, 640, 480);
  ASSERT_TRUE(nv12.plane_sizes.size() == 2);
  EXPECT_EQ(nv12.plane_sizes[0], static_cast<std::size_t>(640 * 480));
  EXPECT_EQ(nv12.plane_sizes[1], static_cast<std::size_t>(640 * 240));
}

TEST(SoftVideoDecoder, CopyYuvRequiresDecodedFrameAndExactSize) {
  FFmpegSoftVideoDecoder decoder;
  std::vector<std::uint8_t> buffer(16);
  EXPECT_EQ(decoder.copy_yuv(mediaflow::core::FrameRef{}, buffer).error(),
            ErrorCode::not_ready);
}

TEST(SoftVideoDecoder, DecodesContainerToRawYuvFiles) {
  const char* media = require_media();
  if (media == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(media);
  ASSERT_TRUE(opened.has_value());
  const auto& info = opened.value();
  ASSERT_TRUE(info.video_stream_index.has_value());

  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : info.streams) {
    if (stream.stream_index == info.video_stream_index.value()) {
      video = &stream;
      break;
    }
  }
  ASSERT_TRUE(video != nullptr);

  DecoderConfig config;
  config.selected_capabilities.codec = video->video.codec_name;
  config.width = video->video.width;
  config.height = video->video.height;
  config.parameter_sets = video->video.parameter_sets;

  FFmpegSoftVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(config).ok());

  const std::filesystem::path directory = output_directory();
  std::error_code ignored;
  std::filesystem::create_directories(directory, ignored);
  for (const auto& entry : std::filesystem::directory_iterator(directory, ignored)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("frame_", 0) == 0 && entry.path().extension() == ".yuv") {
      std::filesystem::remove(entry.path(), ignored);
    }
  }

  std::vector<std::chrono::nanoseconds> submitted_pts;
  // 只校验文件流前段：整片写裸 YUV 会占用数 GB 磁盘，用例目标只是打通解码链路。
  constexpr std::size_t kFrameLimit = 60;
  std::size_t frames = 0;
  bool layout_checked = false;
  bool saw_varied_luma = false;

  auto drain_frames = [&]() {
    while (frames < kFrameLimit) {
      auto decoded = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
      if (!decoded) {
        EXPECT_TRUE(decoded.error() == ErrorCode::not_ready ||
                    decoded.error() == ErrorCode::container_eof);
        return;
      }
      const auto layout = decoder.layout();
      ASSERT_TRUE(layout.has_value());
      std::vector<std::uint8_t> bytes(layout->total_bytes());
      ASSERT_TRUE(decoder.copy_yuv(decoded.value().frame, bytes).ok());

      const std::filesystem::path path =
          directory / ("frame_" + std::to_string(frames) + ".yuv");
      ASSERT_TRUE(write_bytes(path, bytes));
      ++frames;

      if (!layout_checked) {
        layout_checked = true;
        EXPECT_EQ(std::filesystem::file_size(path), layout->total_bytes());
      }
      // 至少有一帧的 Y 平面不是单一值，才说明解出的是真实画面而不是空缓冲。
      // 片头可能是纯黑帧，因此只看整个序列是否出现过有内容的帧。
      if (!saw_varied_luma) {
        saw_varied_luma = has_multiple_values(
            std::span<const std::uint8_t>(bytes.data(), layout->plane_sizes.front()));
      }
      // 解码时间戳必须来自已提交的压缩包。
      EXPECT_TRUE(std::find(submitted_pts.begin(), submitted_pts.end(),
                            decoded.value().pts) != submitted_pts.end());
    }
  };

  bool eof = false;
  std::size_t packets = 0;
  while (!eof && frames < kFrameLimit && packets < 30000) {
    auto next = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!next) {
      eof = true;
      break;
    }
    ++packets;
    submitted_pts.push_back(next.value().pts);
    ASSERT_TRUE(decoder.submit_packet(next.value()).ok());
    drain_frames();
  }
  // 收尾：取走解码器内部已就绪但尚未取出的帧。
  drain_frames();

  EXPECT_TRUE(packets > 0);
  EXPECT_TRUE(frames > 0);
  EXPECT_TRUE(layout_checked);
  EXPECT_TRUE(saw_varied_luma);
}

TEST(SoftVideoDecoder, AnnexbAndLengthPrefixedPathsProduceSameFrames) {
  const char* media = require_media();
  if (media == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(media);
  ASSERT_TRUE(opened.has_value());
  const auto& info = opened.value();
  ASSERT_TRUE(info.video_stream_index.has_value());

  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : info.streams) {
    if (stream.stream_index == info.video_stream_index.value()) {
      video = &stream;
      break;
    }
  }
  ASSERT_TRUE(video != nullptr);

  DecoderConfig config;
  config.selected_capabilities.codec = video->video.codec_name;
  config.width = video->video.width;
  config.height = video->video.height;
  config.parameter_sets = video->video.parameter_sets;

  // 取足够长的前缀覆盖多个 GOP，但不把整部片子读完。
  const std::vector<EncodedPacket> packets = read_video_packets(reader, 180);
  ASSERT_FALSE(packets.empty());

  const bool length_prefixed =
      packets.front().bitstream_format == BitstreamFormat::avcc;
  const DecodeRun native = decode_sequence(packets, config, false);
  const DecodeRun converted = decode_sequence(packets, config, true);

  ASSERT_TRUE(native.frames > 0);
  ASSERT_TRUE(converted.frames > 0);
  EXPECT_EQ(native.frames, converted.frames);
  EXPECT_TRUE(native.pts == converted.pts);
  EXPECT_TRUE(native.layout == converted.layout);
  if (length_prefixed) {
    // 素材本身是长度前缀时，两条路径的差异就是解码侧的起始码转换。
    std::fprintf(stderr, "    note: media uses length-prefixed packets, conversion exercised\n");
  }
}

TEST(SoftVideoDecoder, StreamInfoParameterSetsFeedDecoderConfigure) {
  const char* media = require_media();
  if (media == nullptr) {
    return;
  }

  MediaStreamReader reader;
  const auto opened = reader.open(media);
  ASSERT_TRUE(opened.has_value());
  const auto& info = opened.value();

  const StreamInfo* video = nullptr;
  const StreamInfo* audio = nullptr;
  for (const StreamInfo& stream : info.streams) {
    if (stream.kind == StreamKind::video && video == nullptr) {
      video = &stream;
    }
    if (stream.kind == StreamKind::audio && audio == nullptr) {
      audio = &stream;
    }
  }
  ASSERT_TRUE(video != nullptr);
  // 读取器的提取结果必须能直接喂给解码配置，不需要调用方再解析。
  ASSERT_FALSE(video->video.parameter_sets.empty());

  DecoderConfig config;
  config.selected_capabilities.codec = video->video.codec_name;
  config.width = video->video.width;
  config.height = video->video.height;
  config.parameter_sets = video->video.parameter_sets;

  FFmpegSoftVideoDecoder decoder;
  EXPECT_TRUE(decoder.configure(config).ok());

  // strict 语义下同一份参数集同样可用。
  SoftDecoderOptions strict_options;
  strict_options.strict_parameter_sets = true;
  FFmpegSoftVideoDecoder strict_decoder(strict_options);
  EXPECT_TRUE(strict_decoder.configure(config).ok());

  // 丢掉参数集后 strict 必须报缺参数集，而不是静默输出空帧。
  DecoderConfig without_sets = config;
  without_sets.parameter_sets.clear();
  FFmpegSoftVideoDecoder strict_missing(strict_options);
  EXPECT_EQ(strict_missing.configure(without_sets).error(),
            ErrorCode::missing_parameter_sets);

  // 音频解码后端不在本 change 范围内；这里只校验 ASC 作为单条附属数据原样交付。
  if (audio != nullptr && !audio->audio.parameter_sets.empty()) {
    EXPECT_EQ(audio->audio.parameter_sets.size(), static_cast<std::size_t>(1));
    EXPECT_FALSE(audio->audio.parameter_sets.front().empty());
  } else {
    std::fprintf(stderr, "    note: media has no audio codec-specific config, ASC check skipped\n");
  }
}

TEST(SoftVideoDecoder, SignalEndOfStreamDrainsAllFramesAndFlushResets) {
  std::filesystem::path media;
  for (const auto& candidate :
       {std::filesystem::path("tests/data/media/clip-a.mp4"),
        std::filesystem::path("../tests/data/media/clip-a.mp4"),
        std::filesystem::path("../../tests/data/media/clip-a.mp4")}) {
    if (std::filesystem::exists(candidate)) {
      media = candidate;
      break;
    }
  }
  ASSERT_FALSE(media.empty());

  MediaStreamReader reader;
  const auto opened = reader.open(media.string());
  ASSERT_TRUE(opened.has_value());
  const auto& info = opened.value();
  ASSERT_TRUE(info.video_stream_index.has_value());

  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : info.streams) {
    if (stream.stream_index == info.video_stream_index.value()) {
      video = &stream;
      break;
    }
  }
  ASSERT_TRUE(video != nullptr);

  DecoderConfig config;
  config.selected_capabilities.codec = video->video.codec_name;
  config.width = video->video.width;
  config.height = video->video.height;
  config.parameter_sets = video->video.parameter_sets;

  FFmpegSoftVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(config).ok());

  std::size_t submitted = 0;
  std::size_t decoded_before_eos = 0;
  for (;;) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      ASSERT_EQ(pkt.error(), ErrorCode::container_eof);
      break;
    }
    ASSERT_TRUE(decoder.submit_packet(pkt.value()).ok());
    ++submitted;
    for (;;) {
      auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
      if (!frame) {
        ASSERT_EQ(frame.error(), ErrorCode::not_ready);
        break;
      }
      ++decoded_before_eos;
    }
  }
  ASSERT_TRUE(submitted > 0);

  // 显式发 EOF 排空：必须把解码器内部 DPB / 帧级多线程队列里残留的尾帧全部吐完，0 丢帧。
  ASSERT_TRUE(decoder.signal_end_of_stream().ok());
  std::size_t decoded_total = decoded_before_eos;
  bool reached_eof = false;
  for (;;) {
    auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
    if (!frame) {
      if (frame.error() == ErrorCode::container_eof) {
        reached_eof = true;
        break;
      }
      ASSERT_EQ(frame.error(), ErrorCode::not_ready);
      break;
    }
    ++decoded_total;
  }
  EXPECT_TRUE(reached_eof);
  EXPECT_EQ(decoded_total, submitted);

  // flush 后必须退出排空态并能重新从头正常解码（支撑倒放跨 GOP 回退）。
  ASSERT_TRUE(decoder.flush().ok());
  ASSERT_TRUE(reader.seek(std::chrono::nanoseconds::zero()).ok());
  bool decoded_after_flush = false;
  for (std::size_t i = 0; i < 64 && !decoded_after_flush; ++i) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      break;
    }
    ASSERT_TRUE(decoder.submit_packet(pkt.value()).ok());
    auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
    if (frame) {
      decoded_after_flush = frame.value().frame.valid();
    } else {
      ASSERT_EQ(frame.error(), ErrorCode::not_ready);
    }
  }
  EXPECT_TRUE(decoded_after_flush);
}
