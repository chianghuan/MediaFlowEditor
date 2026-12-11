// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::BufferTraits;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FixedIntervalClock;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::core::sync_wait;
using mediaflow::ffmpeg::ContainerInfo;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::FFmpegSoftVideoDecoder;
using mediaflow::ffmpeg::FFmpegSoftVideoEncoder;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::MuxStage;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::hal::BitDepth;
using mediaflow::hal::ColorInfo;
using mediaflow::hal::ColorPrimaries;
using mediaflow::hal::ColorRange;
using mediaflow::hal::EncoderSpeedPreset;
using mediaflow::hal::GpuTexture;
using mediaflow::hal::MatrixCoefficients;
using mediaflow::hal::MuxOptions;
using mediaflow::hal::PixelFormat;
using mediaflow::hal::StreamParams;
using mediaflow::hal::TextureKind;
using mediaflow::hal::TransferFunction;
using mediaflow::hal::VideoCodec;
using mediaflow::hal::VideoEncoderConfig;
using mediaflow::hal::VideoQualityPreset;
using mediaflow::hal::VideoRateControlMode;

struct TestCpuTexture {
  GpuTexture texture;
  std::vector<std::uint8_t> pixels;
};

struct PatternFramePool {
  PatternFramePool(std::uint32_t width, std::uint32_t height,
                   PixelFormat format = PixelFormat::bgra8)
      : width_(width), height_(height), format_(format), pool_(make_traits(width, height, format), 2) {}

  FrameRef next(std::uint32_t frame_index) {
    BufferHandle handle = pool_.acquire();
    auto* tex = handle.as<TestCpuTexture>();
    for (std::uint32_t y = 0; y < height_; ++y) {
      for (std::uint32_t x = 0; x < width_; ++x) {
        const std::size_t off = (static_cast<std::size_t>(y) * width_ + x) * 4;
        // 含高频棋盘与运动条纹，确保不同画质档位下码率差异明显。
        const auto r = static_cast<std::uint8_t>((x * 3 + frame_index * 11) & 0xFF);
        const auto g = static_cast<std::uint8_t>((y * 5 + frame_index * 7) & 0xFF);
        const auto b = static_cast<std::uint8_t>((((x ^ y) + frame_index * 19)) & 0xFF);
        if (format_ == PixelFormat::bgra8) {
          tex->pixels[off + 0] = b;
          tex->pixels[off + 1] = g;
          tex->pixels[off + 2] = r;
          tex->pixels[off + 3] = 255;
        } else {
          tex->pixels[off + 0] = r;
          tex->pixels[off + 1] = g;
          tex->pixels[off + 2] = b;
          tex->pixels[off + 3] = 255;
        }
      }
    }
    return FrameRef(std::move(handle));
  }

 private:
  static BufferTraits make_traits(std::uint32_t width, std::uint32_t height, PixelFormat format) {
    BufferTraits traits;
    traits.create = [width, height, format]() -> void* {
      auto* tex = new TestCpuTexture{};
      tex->pixels.resize(static_cast<std::size_t>(width) * height * 4);
      tex->texture.native_texture = tex->pixels.data();
      tex->texture.width = width;
      tex->texture.height = height;
      tex->texture.format = format;
      tex->texture.kind = TextureKind::cpu_buffer;
      return tex;
    };
    traits.destroy = [](void* ptr) { delete static_cast<TestCpuTexture*>(ptr); };
    return traits;
  }

  std::uint32_t width_;
  std::uint32_t height_;
  PixelFormat format_;
  FrameBufferPool pool_;
};

std::filesystem::path temp_mp4_path(const std::string& name) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "mediaflow_soft_video_encoder_tests";
  std::filesystem::create_directories(dir);
  const std::filesystem::path path = dir / name;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  return path;
}

std::vector<EncodedPacket> encode_sequence(FFmpegSoftVideoEncoder& encoder, std::uint32_t width,
                                           std::uint32_t height, std::uint32_t frame_count,
                                           const FixedIntervalClock& clock) {
  PatternFramePool pool(width, height);
  std::vector<EncodedPacket> packets;
  for (std::uint32_t i = 0; i < frame_count; ++i) {
    FrameRef frame = pool.next(i);
    const Status submitted = encoder.submit_frame(frame, clock.timestamp(i));
    if (!submitted.ok()) {
      return {};
    }
    for (;;) {
      Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
      if (!pkt) {
        break;
      }
      packets.push_back(std::move(pkt).value());
    }
  }
  if (!encoder.flush().ok()) {
    return {};
  }
  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(encoder.retrieve_packet());
    if (!pkt) {
      break;
    }
    packets.push_back(std::move(pkt).value());
  }
  return packets;
}

std::size_t find_mp4_atom_offset(const std::filesystem::path& path, const char fourcc[4]) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::string::npos;
  }
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
  std::size_t pos = 0;
  while (pos + 8 <= bytes.size()) {
    const std::uint64_t size = (static_cast<std::uint64_t>(bytes[pos]) << 24) |
                               (static_cast<std::uint64_t>(bytes[pos + 1]) << 16) |
                               (static_cast<std::uint64_t>(bytes[pos + 2]) << 8) |
                               static_cast<std::uint64_t>(bytes[pos + 3]);
    if (std::memcmp(bytes.data() + pos + 4, fourcc, 4) == 0) {
      return pos;
    }
    if (size < 8) {
      break;
    }
    pos += static_cast<std::size_t>(size);
  }
  return std::string::npos;
}

std::size_t decode_mp4_frame_count(const std::filesystem::path& path,
                                   std::uint32_t& out_width, std::uint32_t& out_height,
                                   bool& pts_strictly_increasing) {
  MediaStreamReader reader;
  Expected<ContainerInfo> info = reader.open(path.string());
  if (!info) {
    return 0;
  }
  const mediaflow::ffmpeg::StreamInfo* video = nullptr;
  for (const auto& s : info.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
      break;
    }
  }
  if (video == nullptr) {
    return 0;
  }

  FFmpegSoftVideoDecoder decoder;
  mediaflow::hal::DecoderConfig dec_cfg;
  dec_cfg.selected_capabilities = decoder.query_capabilities();
  dec_cfg.selected_capabilities.codec = video->video.codec_name;
  dec_cfg.width = video->video.width;
  dec_cfg.height = video->video.height;
  dec_cfg.parameter_sets = video->video.parameter_sets;
  if (!decoder.configure(dec_cfg).ok()) {
    return 0;
  }

  std::size_t decoded_frames = 0;
  bool has_last_pts = false;
  std::chrono::nanoseconds last_pts{0};
  pts_strictly_increasing = true;
  VideoToken token;

  auto drain_decoder = [&]() {
    for (;;) {
      Expected<mediaflow::hal::DecodedFrame> frame = sync_wait(decoder.retrieve(token));
      if (!frame) {
        break;
      }
      out_width = frame.value().width;
      out_height = frame.value().height;
      if (has_last_pts && frame.value().pts <= last_pts) {
        pts_strictly_increasing = false;
      }
      last_pts = frame.value().pts;
      has_last_pts = true;
      ++decoded_frames;
    }
  };

  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain_decoder();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      return 0;
    }
    drain_decoder();
  }
  return decoded_frames;
}

}  // namespace

TEST(FFmpegSoftVideoEncoder, RejectsInvalidAndOddDimensions) {
  FFmpegSoftVideoEncoder encoder;
  EXPECT_EQ(encoder.flush().error(), ErrorCode::not_ready);

  VideoEncoderConfig bad;
  bad.width = 0;
  bad.height = 180;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 321;  // 奇数宽度被 YUV420P 拒绝
  bad.height = 180;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.width = 320;
  bad.height = 180;
  bad.fps_numerator = 0;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::invalid_argument);

  bad.fps_numerator = 30;
  bad.codec = VideoCodec::av1;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::unsupported_format);

  bad.codec = VideoCodec::h264;
  bad.input_color.bit_depth = BitDepth::bit10;
  EXPECT_EQ(encoder.configure(bad).error(), ErrorCode::unsupported_format);
}

TEST(FFmpegSoftVideoEncoder, H264RoundTripWithBFramesAndFastStart) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::h264;
  config.width = 320;
  config.height = 180;
  config.fps_numerator = 30000;
  config.fps_denominator = 1001;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.rate_control = VideoRateControlMode::preset_auto;
  config.quality_preset = VideoQualityPreset::high;
  config.max_b_frames = 2;
  config.input_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                 MatrixCoefficients::bt709, ColorRange::limited, BitDepth::bit8};

  ASSERT_TRUE(encoder.configure(config).ok());
  EXPECT_FALSE(encoder.backend_name().empty());
  const auto params = encoder.stream_params();
  EXPECT_EQ(params.width, std::uint32_t{320});
  EXPECT_EQ(params.height, std::uint32_t{180});
  ASSERT_TRUE(params.parameter_sets.size() >= 2);  // SPS + PPS

  const FixedIntervalClock clock(30000, 1001);
  constexpr std::uint32_t kFrameCount = 30;
  const std::vector<EncodedPacket> packets =
      encode_sequence(encoder, 320, 180, kFrameCount, clock);
  ASSERT_EQ(packets.size(), static_cast<std::size_t>(kFrameCount));

  // 封装到真实 MP4（开启 +faststart 与容器元数据），校验含 B 帧重排 PTS 的码流可正常封装。
  const std::filesystem::path mp4 = temp_mp4_path("h264_bframes_faststart.mp4");
  MuxStage mux;
  StreamParams stream;
  stream.kind = StreamKind::video;
  stream.video = params;
  MuxOptions mux_opts;
  mux_opts.interleave = true;
  mux_opts.fast_start = true;
  mux_opts.metadata = {{"title", "mediaflow-export-test"}};

  ASSERT_TRUE(mux.open(mp4.string(), "mp4", std::span<const StreamParams>(&stream, 1), mux_opts).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  // +faststart 应把 moov atom 放在 mdat atom 之前。
  const std::size_t moov_off = find_mp4_atom_offset(mp4, "moov");
  const std::size_t mdat_off = find_mp4_atom_offset(mp4, "mdat");
  EXPECT_TRUE(moov_off != std::string::npos);
  EXPECT_TRUE(mdat_off != std::string::npos);
  EXPECT_TRUE(moov_off < mdat_off);

  // 回读并全量解码验证帧数、分辨率与严格递增显示 PTS。
  std::uint32_t decoded_w = 0;
  std::uint32_t decoded_h = 0;
  bool pts_monotonic = false;
  const std::size_t decoded = decode_mp4_frame_count(mp4, decoded_w, decoded_h, pts_monotonic);
  EXPECT_EQ(decoded, static_cast<std::size_t>(kFrameCount));
  EXPECT_EQ(decoded_w, std::uint32_t{320});
  EXPECT_EQ(decoded_h, std::uint32_t{180});
  EXPECT_TRUE(pts_monotonic);

  std::error_code ec;
  std::filesystem::remove(mp4, ec);
}

TEST(FFmpegSoftVideoEncoder, AllIntraProducesAllKeyFrames) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::h264;
  config.width = 160;
  config.height = 120;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.keyframe_interval = std::chrono::milliseconds(0);  // All-Intra

  ASSERT_TRUE(encoder.configure(config).ok());
  const FixedIntervalClock clock(30, 1);
  const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, 12, clock);
  ASSERT_EQ(packets.size(), std::size_t{12});
  for (const EncodedPacket& pkt : packets) {
    EXPECT_TRUE(pkt.is_key_frame);
    EXPECT_EQ(pkt.pts.count(), pkt.dts.count());
  }
}

TEST(FFmpegSoftVideoEncoder, QualityPresetUltraProducesLargerOutputThanLow) {
  const FixedIntervalClock clock(30, 1);
  auto encode_bytes = [&](VideoQualityPreset preset) -> std::size_t {
    FFmpegSoftVideoEncoder encoder;
    VideoEncoderConfig config;
    config.codec = VideoCodec::h264;
    config.width = 320;
    config.height = 180;
    config.fps_numerator = 30;
    config.fps_denominator = 1;
    config.speed_preset = EncoderSpeedPreset::fast;
    config.rate_control = VideoRateControlMode::preset_auto;
    config.quality_preset = preset;
    if (!encoder.configure(config).ok()) {
      return 0;
    }
    const std::vector<EncodedPacket> pkts = encode_sequence(encoder, 320, 180, 20, clock);
    std::size_t total = 0;
    for (const EncodedPacket& p : pkts) {
      total += p.data.size();
    }
    return total;
  };

  const std::size_t low_bytes = encode_bytes(VideoQualityPreset::low);
  const std::size_t ultra_bytes = encode_bytes(VideoQualityPreset::ultra);
  EXPECT_TRUE(low_bytes > 0);
  EXPECT_TRUE(ultra_bytes > low_bytes);
}

TEST(FFmpegSoftVideoEncoder, HevcRoundTrip) {
  FFmpegSoftVideoEncoder encoder;
  VideoEncoderConfig config;
  config.codec = VideoCodec::hevc;
  config.width = 160;
  config.height = 120;
  config.fps_numerator = 24;
  config.fps_denominator = 1;
  config.speed_preset = EncoderSpeedPreset::fast;
  config.max_b_frames = 0;

  const Status configured = encoder.configure(config);
  if (configured.error() == ErrorCode::unsupported_format) {
    return;  // 无 libx265/HEVC 编码器环境自动跳过
  }
  ASSERT_TRUE(configured.ok());
  const auto params = encoder.stream_params();
  ASSERT_TRUE(params.parameter_sets.size() >= 3);  // VPS + SPS + PPS

  const FixedIntervalClock clock(24, 1);
  const std::vector<EncodedPacket> packets = encode_sequence(encoder, 160, 120, 12, clock);
  ASSERT_EQ(packets.size(), std::size_t{12});

  const std::filesystem::path mp4 = temp_mp4_path("hevc_roundtrip.mp4");
  MuxStage mux;
  StreamParams stream;
  stream.kind = StreamKind::video;
  stream.video = params;
  ASSERT_TRUE(mux.open(mp4.string(), "mp4", std::span<const StreamParams>(&stream, 1)).ok());
  ASSERT_TRUE(mux.write_header().ok());
  for (const EncodedPacket& pkt : packets) {
    ASSERT_TRUE(mux.submit_packet(pkt).ok());
  }
  ASSERT_TRUE(mux.write_trailer().ok());
  mux.close();

  std::uint32_t decoded_w = 0;
  std::uint32_t decoded_h = 0;
  bool pts_monotonic = false;
  const std::size_t decoded = decode_mp4_frame_count(mp4, decoded_w, decoded_h, pts_monotonic);
  EXPECT_EQ(decoded, std::size_t{12});
  EXPECT_EQ(decoded_w, std::uint32_t{160});
  EXPECT_EQ(decoded_h, std::uint32_t{120});
  EXPECT_TRUE(pts_monotonic);

  std::error_code ec;
  std::filesystem::remove(mp4, ec);
}
