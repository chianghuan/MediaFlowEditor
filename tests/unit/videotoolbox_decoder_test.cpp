// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/platform/apple/apple_backends.hpp"
#include "mediaflow/platform/apple/videotoolbox_decoder.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BackendKind;
using mediaflow::core::BackendRegistry;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FrameRef;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::VideoSurface;
using mediaflow::ffmpeg::BitstreamFormat;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::MultiStreamReader;
using mediaflow::ffmpeg::StreamInfo;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::hal::DecodedPixelFormat;
using mediaflow::hal::DecoderCapabilities;
using mediaflow::hal::DecoderConfig;
using mediaflow::platform::apple::VideoToolboxOptions;
using mediaflow::platform::apple::VideoToolboxVideoDecoder;
using mediaflow::platform::apple::kVideoToolboxDecoderName;
using mediaflow::platform::apple::register_apple_backends;

std::filesystem::path find_test_file(std::string_view relative) {
  for (const auto& prefix :
       {std::filesystem::path("."), std::filesystem::path(".."), std::filesystem::path("../..")}) {
    const std::filesystem::path candidate = prefix / relative;
    if (std::filesystem::exists(candidate)) {
      return candidate;
    }
  }
  return {};
}

DecoderConfig make_config(std::string_view codec, std::uint32_t width, std::uint32_t height) {
  DecoderConfig config;
  config.selected_capabilities.codec = codec;
  config.width = width;
  config.height = height;
  return config;
}

std::vector<std::uint8_t> avcc_to_annexb(std::span<const std::uint8_t> input) {
  std::vector<std::uint8_t> out;
  std::size_t pos = 0;
  while (pos + 4 <= input.size()) {
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24) |
                            (static_cast<std::size_t>(input[pos + 1]) << 16) |
                            (static_cast<std::size_t>(input[pos + 2]) << 8) |
                            static_cast<std::size_t>(input[pos + 3]);
    pos += 4;
    if (len == 0 || len > input.size() - pos) {
      break;
    }
    out.insert(out.end(), {0, 0, 0, 1});
    out.insert(out.end(), input.begin() + static_cast<std::ptrdiff_t>(pos),
               input.begin() + static_cast<std::ptrdiff_t>(pos + len));
    pos += len;
  }
  return out;
}

bool has_varied_bytes(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return false;
  }
  return std::any_of(bytes.begin(), bytes.end(),
                     [first = bytes.front()](std::uint8_t v) { return v != first; });
}

class FileOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view path) override {
    if (!std::filesystem::is_regular_file(std::filesystem::path(std::string(path)))) {
      return ErrorCode::container_open_failed;
    }
    return SourceId{++next_};
  }

 private:
  SourceId next_ = 0;
};

class CountingSurface final : public VideoSurface {
 public:
  SurfaceInfo info() const override { return SurfaceInfo{1280, 720}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
  void on_flow_destroy() noexcept override { renderer_.release_resources(); }
  Status present(const VideoToken&, const FrameRef& frame) override {
    if (!frame.valid()) {
      return ErrorCode::invalid_argument;
    }
    presented_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  std::uint64_t presented() const noexcept { return presented_.load(std::memory_order_relaxed); }

 private:
  mediaflow::platform::common::DesktopCpuRenderer renderer_;
  std::atomic<std::uint64_t> presented_{0};
};

}  // namespace

TEST(VideoToolboxDecoder, QueryCapabilitiesAndRejectsInvalidConfigure) {
  VideoToolboxVideoDecoder decoder;
  const DecoderCapabilities caps = decoder.query_capabilities();
  EXPECT_EQ(caps.codec, std::string_view("h264"));
  EXPECT_TRUE(caps.max_width >= 4096);
  EXPECT_TRUE(caps.max_height >= 4096);
  EXPECT_TRUE(caps.supports_adaptive_resolution);

  EXPECT_EQ(decoder.configure(make_config("h264", 0, 480)).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.configure(make_config("vp9", 640, 480)).error(), ErrorCode::unsupported_format);

  VideoToolboxOptions strict_opts;
  strict_opts.strict_parameter_sets = true;
  VideoToolboxVideoDecoder strict_decoder(strict_opts);
  EXPECT_EQ(strict_decoder.configure(make_config("h264", 640, 480)).error(),
            ErrorCode::missing_parameter_sets);
}

TEST(VideoToolboxDecoder, DecodesRealH264WithEosDrainMonotonicPtsAndFlush) {
  const std::filesystem::path media = find_test_file("tests/data/media/clip-a.mp4");
  ASSERT_FALSE(media.empty());

  MultiStreamReader reader;
  const auto opened = reader.open(media.string());
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened.value().video_stream_index.has_value());

  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : opened.value().streams) {
    if (stream.stream_index == opened.value().video_stream_index.value()) {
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

  VideoToolboxVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(config).ok());
  EXPECT_TRUE(decoder.using_hardware_decoder());

  std::size_t submitted = 0;
  std::size_t decoded_count = 0;
  std::chrono::nanoseconds prev_pts = std::chrono::nanoseconds::min();
  bool saw_varied_luma = false;

  bool saw_eof = false;
  auto consume_ready = [&](bool expect_eof_ok) {
    for (;;) {
      auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
      if (!frame) {
        if (expect_eof_ok && frame.error() == ErrorCode::container_eof) {
          saw_eof = true;
          return;
        }
        ASSERT_EQ(frame.error(), ErrorCode::not_ready);
        return;
      }
      ASSERT_TRUE(frame.value().frame.valid());
      EXPECT_TRUE(frame.value().pixel_format == DecodedPixelFormat::nv12);
      EXPECT_EQ(frame.value().width, video->video.width);
      EXPECT_EQ(frame.value().height, video->video.height);
      const std::size_t expected_bytes =
          static_cast<std::size_t>(video->video.width) * video->video.height * 3 / 2;
      EXPECT_EQ(frame.value().frame.size(), expected_bytes);
      EXPECT_TRUE(frame.value().pts >= prev_pts);
      prev_pts = frame.value().pts;
      if (!saw_varied_luma) {
        const auto* y = static_cast<const std::uint8_t*>(frame.value().frame.payload());
        saw_varied_luma = has_varied_bytes(
            std::span<const std::uint8_t>(y, static_cast<std::size_t>(video->video.width) *
                                                 video->video.height));
      }
      ++decoded_count;
    }
  };

  for (;;) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      ASSERT_EQ(pkt.error(), ErrorCode::container_eof);
      break;
    }
    ASSERT_TRUE(decoder.submit_packet(pkt.value()).ok());
    ++submitted;
    consume_ready(false);
  }
  ASSERT_TRUE(submitted > 0);

  ASSERT_TRUE(decoder.signal_end_of_stream().ok());
  consume_ready(true);
  EXPECT_TRUE(saw_eof);
  EXPECT_EQ(decoded_count, submitted);
  EXPECT_TRUE(saw_varied_luma);

  // flush 后必须能重新从头解码（支撑 seek 与倒放切 GOP）。
  ASSERT_TRUE(decoder.flush().ok());
  ASSERT_TRUE(reader.seek(std::chrono::nanoseconds::zero()).ok());
  bool decoded_after_flush = false;
  for (std::size_t i = 0; i < 32 && !decoded_after_flush; ++i) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      break;
    }
    ASSERT_TRUE(decoder.submit_packet(pkt.value()).ok());
    auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
    if (frame && frame.value().frame.valid()) {
      decoded_after_flush = true;
    }
  }
  EXPECT_TRUE(decoded_after_flush);
}

TEST(VideoToolboxDecoder, Reorders1080pBFrameStreamInStrictPresentationOrder) {
  const std::filesystem::path media = find_test_file("tests/data/media/BigBuckBunny.mp4");
  if (media.empty()) {
    return;
  }

  MultiStreamReader reader;
  const auto opened = reader.open(media.string());
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened.value().video_stream_index.has_value());

  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : opened.value().streams) {
    if (stream.stream_index == opened.value().video_stream_index.value()) {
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

  VideoToolboxVideoDecoder decoder;
  ASSERT_TRUE(decoder.configure(config).ok());
  EXPECT_TRUE(decoder.using_hardware_decoder());

  constexpr std::size_t kPacketLimit = 90;
  std::size_t submitted = 0;
  std::vector<std::chrono::nanoseconds> out_pts;
  for (std::size_t i = 0; i < kPacketLimit; ++i) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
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
      out_pts.push_back(frame.value().pts);
    }
  }
  ASSERT_TRUE(decoder.signal_end_of_stream().ok());
  for (;;) {
    auto frame = mediaflow::core::sync_wait(decoder.retrieve(VideoToken{}));
    if (!frame) {
      EXPECT_TRUE(frame.error() == ErrorCode::container_eof ||
                  frame.error() == ErrorCode::not_ready);
      break;
    }
    out_pts.push_back(frame.value().pts);
  }

  EXPECT_EQ(out_pts.size(), submitted);
  for (std::size_t i = 1; i < out_pts.size(); ++i) {
    EXPECT_TRUE(out_pts[i] >= out_pts[i - 1]);
  }
}

TEST(VideoToolboxDecoder, AnnexbAndAvccProduceSameFrameCountAndPts) {
  const std::filesystem::path media = find_test_file("tests/data/media/clip-a.mp4");
  ASSERT_FALSE(media.empty());

  MultiStreamReader reader;
  const auto opened = reader.open(media.string());
  ASSERT_TRUE(opened.has_value());
  const StreamInfo* video = nullptr;
  for (const StreamInfo& stream : opened.value().streams) {
    if (stream.kind == StreamKind::video) {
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

  std::vector<EncodedPacket> packets;
  for (std::size_t i = 0; i < 45; ++i) {
    auto pkt = mediaflow::core::sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      break;
    }
    packets.push_back(std::move(pkt.value()));
  }
  ASSERT_FALSE(packets.empty());

  auto run_all = [&](bool to_annexb) {
    VideoToolboxVideoDecoder dec;
    std::vector<std::chrono::nanoseconds> pts_list;
    if (!dec.configure(config).ok()) {
      return pts_list;
    }
    std::vector<std::vector<std::uint8_t>> storage;
    storage.reserve(packets.size());
    for (const EncodedPacket& src : packets) {
      EncodedPacket pkt = src;
      if (to_annexb && src.bitstream_format == BitstreamFormat::avcc) {
        storage.push_back(avcc_to_annexb(src.data));
        pkt.data = std::span<const std::uint8_t>(storage.back());
        pkt.bitstream_format = BitstreamFormat::annexb;
      }
      if (!dec.submit_packet(pkt).ok()) {
        return pts_list;
      }
      for (;;) {
        auto f = mediaflow::core::sync_wait(dec.retrieve(VideoToken{}));
        if (!f) {
          break;
        }
        pts_list.push_back(f.value().pts);
      }
    }
    static_cast<void>(dec.signal_end_of_stream());
    for (;;) {
      auto f = mediaflow::core::sync_wait(dec.retrieve(VideoToken{}));
      if (!f) {
        break;
      }
      pts_list.push_back(f.value().pts);
    }
    return pts_list;
  };

  const auto avcc_pts = run_all(false);
  const auto annexb_pts = run_all(true);
  ASSERT_FALSE(avcc_pts.empty());
  EXPECT_EQ(avcc_pts.size(), annexb_pts.size());
  EXPECT_TRUE(avcc_pts == annexb_pts);
}

TEST(VideoToolboxDecoder, RegistersInBackendRegistryAndPlaysReverseDraftEndToEnd) {
  BackendRegistry registry;
  ASSERT_TRUE(register_apple_backends(registry).ok());
  EXPECT_TRUE(registry.supports(BackendKind::decoder, kVideoToolboxDecoderName));

  const std::filesystem::path draft_path =
      find_test_file("tests/data/drafts/09-preview-reverse-edit-720p.json");
  if (draft_path.empty()) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  FileOpener opener;
  CountingSurface surface;
  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(register_apple_backends(editor.backends()).ok());
  ASSERT_TRUE(editor.load(json).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  // 跳入倒放段（5500ms）继续播放，验证 VideoToolbox + NV12→BGRA8 NEON 全链路。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(5500)).ok());
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  EXPECT_TRUE(surface.presented() >= 2u);

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}
