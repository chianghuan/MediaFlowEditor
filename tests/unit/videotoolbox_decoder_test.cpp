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
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/platform/apple/apple_backends.hpp"
#include "mediaflow/platform/apple/videotoolbox_decoder.hpp"
#include "mediaflow/platform/macos/coreaudio_output.hpp"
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
using mediaflow::ffmpeg::MediaStreamReader;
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
  void on_pipeline_destroy() noexcept override { renderer_.release_resources(); }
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

  MediaStreamReader reader;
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

  MediaStreamReader reader;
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

  MediaStreamReader reader;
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

TEST(VideoToolboxDecoder, ScrubKeyframeAndExactOn720pStreamPresentsFrames) {
  const std::filesystem::path media = find_test_file("tests/data/media-720p/BigBuckBunny-720p-av.mp4");
  if (media.empty()) {
    return;
  }
  const std::u8string root_u8 = media.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::u8string file_u8 = media.filename().u8string();
  const std::string file(file_u8.begin(), file_u8.end());
  const std::string draft =
      std::string(R"json({"canvas":{"width":1280,"height":720},"assets":[{"id":"a","path":")json") +
      file +
      R"json("}],"tracks":[{"id":"t1","kind":"video","clips":[{"type":"video","asset":"a","timeline":{"start":0,"end":10000},"source":{"in":0,"out":10000}}]}]})json";

  FileOpener opener;
  CountingSurface surface;
  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(register_apple_backends(editor.backends()).ok());
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  ASSERT_TRUE(player.begin_scrub().ok());
  const std::size_t after_begin = surface.presented();

  mediaflow::editor::ScrubOptions kf_opts;
  kf_opts.accuracy = mediaflow::editor::ScrubAccuracy::keyframe;
  ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(5000), kf_opts).ok());
  for (int i = 0; i < 40 && surface.presented() <= after_begin; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(surface.presented() > after_begin);

  const std::size_t after_kf = surface.presented();
  ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(2000)).ok());
  for (int i = 0; i < 40 && surface.presented() <= after_kf; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(surface.presented() > after_kf);

  const std::size_t after_move = surface.presented();
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(2500)).ok());
  EXPECT_TRUE(surface.presented() > after_move);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(2'500'000'000));

  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(VideoToolboxDecoder, ScrubEndResumePlaybackAdvancesPromptlyWithAudio) {
  const std::filesystem::path media = find_test_file("tests/data/media-720p/BigBuckBunny-720p-av.mp4");
  if (media.empty()) {
    return;
  }
  const std::u8string root_u8 = media.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::u8string file_u8 = media.filename().u8string();
  const std::string file(file_u8.begin(), file_u8.end());
  const std::string draft =
      std::string(R"json({"canvas":{"width":1280,"height":720},"assets":[{"id":"a","path":")json") +
      file +
      R"json("}],"tracks":[)json" +
      R"json({"id":"v1","kind":"video","clips":[{"type":"video","asset":"a","timeline":{"start":0,"end":10000},"source":{"in":0,"out":10000}}]},)json" +
      R"json({"id":"a1","kind":"audio","clips":[{"type":"audio","asset":"a","timeline":{"start":0,"end":10000},"source":{"in":0,"out":10000}}]})json" +
      R"json(]})json";

  FileOpener opener;
  CountingSurface surface;
  mediaflow::platform::macos::DesktopAudioOutput audio_output;
  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(register_apple_backends(editor.backends()).ok());
  ASSERT_TRUE(editor.load(draft).ok());
  mediaflow::core::Status attached = editor.attach_surface(surface, &audio_output);
  if (!attached.ok() && attached.error() == ErrorCode::audio_failed) {
    attached = editor.attach_surface(surface, nullptr);
  }
  ASSERT_TRUE(attached.ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  // 模拟多轮真实拖动：包含快速跨 GOP、慢速同 GOP、反向拖动、单点点击、极速连发、贴近末尾与开头。
  struct ScrubCase {
    std::vector<std::int64_t> moves_ms;
    std::int64_t move_gap_ms;
    std::int64_t end_ms;
    std::int64_t play_wait_ms;
  };
  const std::vector<ScrubCase> cases = {
      {{2000, 5000, 7500}, 15, 7517, 150},
      {{7000, 6200, 4100}, 15, 4123, 20},
      {{4150, 4200, 4260}, 15, 4311, 5},
      {{4311}, 0, 4311, 50},  // 单点点击（无拖动）
      {{1000, 1200, 1400, 1600, 1800, 2000, 2200, 2400, 2600, 2800, 3000}, 2, 3050, 100},  // 极速连发正向
      {{8000, 7800, 7600, 7400, 7200, 7000, 6800, 6600, 6400, 6200, 6000}, 2, 5980, 100},  // 极速连发反向
      {{9200, 8800, 1200}, 5, 1234, 10},
      {{100, 50, 0}, 5, 17, 100},
      {{9500, 9900}, 10, 9850, 100},
      {{9950, 10000}, 5, 10000, 100},  // 拖到最右端 100%
      {{9950, 9985}, 5, 9985, 100},    // 拖到极接近末尾（audio duration=9984ms < video 10000ms!）
      {{3000}, 0, 3000, 50},
      {{8000, 2000, 6000, 3500}, 1, 3541, 100},
      {{5000, 5050, 5100, 5150, 5200, 5250, 5300}, 10, 5320, 100},  // 慢拖同 GOP
      {{5300, 5250, 5200, 5150, 5100, 5050, 5000}, 10, 4980, 100},  // 慢拖反向
  };

  for (std::size_t round = 0; round < cases.size(); ++round) {
    const auto& c = cases[round];
    ASSERT_TRUE(player.begin_scrub().ok());
    for (std::int64_t ms : c.moves_ms) {
      ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(ms)).ok());
      if (c.move_gap_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(c.move_gap_ms));
      }
    }
    const auto end_t0 = std::chrono::steady_clock::now();
    const mediaflow::core::Status end_st = player.end_scrub(std::chrono::milliseconds(c.end_ms));
    const auto end_ms_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - end_t0)
                                 .count();
    ASSERT_TRUE(end_st.ok());

    const auto play_t0 = std::chrono::steady_clock::now();
    const mediaflow::core::Status play_st = player.play();
    const auto play_ms_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - play_t0)
                                  .count();
    ASSERT_TRUE(play_st.ok());

    const std::size_t base_presented = surface.presented();
    const std::int64_t base_playhead_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(player.snapshot().playhead).count();

    std::int64_t first_frame_ms = -1;
    std::int64_t playhead_move_ms = -1;
    for (int i = 0; i < 100; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - play_t0)
                               .count();
      if (first_frame_ms < 0 && surface.presented() >= base_presented + 2) {
        first_frame_ms = elapsed;
      }
      const auto cur_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(player.snapshot().playhead).count();
      if (playhead_move_ms < 0 && cur_ms >= base_playhead_ms + 60) {
        playhead_move_ms = elapsed;
      }
      if (first_frame_ms >= 0 && playhead_move_ms >= 0) {
        break;
      }
    }
    if (c.end_ms < 9900 || c.end_ms == 10000) {
      EXPECT_TRUE(first_frame_ms >= 0 && first_frame_ms < 500);
      EXPECT_TRUE(playhead_move_ms >= 0 && playhead_move_ms < 500);
    }
    (void)end_ms_cost;
    (void)play_ms_cost;
    if (c.play_wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(c.play_wait_ms));
    }
  }

  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(VideoToolboxDecoder, Draft01LargeContinuousBackwardScrubResumesPromptly) {
  const std::filesystem::path draft_path = find_test_file("tests/data/drafts/01-single-clip.json");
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
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // 模拟大幅度连续来回拖动，并在往回拉后松手（复现草稿 01 场景）。
  struct Wave {
    std::vector<std::int64_t> points_ms;
    int step_sleep_ms;
  };
  const std::vector<Wave> waves = {
      // 大幅度向前再向后拉到非帧边界落点 3917ms（贴近 4.167s 关键帧前的长 GOP 尾部）
      {{1000, 3000, 5500, 8200, 7000, 5200, 3917}, 8},
      // 大幅度连续来回甩动，最后往回拉到 7923ms（4.167s~8.333s GOP 尾部）
      {{2000, 6000, 8600, 4000, 8400, 8100, 7923}, 5},
      // 极速 1ms 连续拉动往回拉到 3517ms
      {{500, 2500, 4500, 6500, 8500, 6000, 4000, 3517}, 1},
      // 往回拉到 1517ms
      {{8000, 7000, 6000, 5000, 4000, 3000, 2000, 1517}, 6},
      // 连续往复大幅度拖动后往回拉到 4050ms（60fps 源帧落在 30fps 槽位后半段）
      {{1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 8500, 7500,
        6500, 5500, 4500, 3500, 2500, 1500, 500,  2000, 4000, 6000,
        8000, 7200, 6400, 5600, 4800, 4050},
       4},
      // 往回拉到 8217ms
      {{8800, 8600, 8400, 8217}, 10},
      // 往回拉到 4217ms（刚过 4.167s 关键帧）
      {{8500, 6500, 4217}, 4},
      // 往回拉到 4117ms（紧贴 4.167s 关键帧前）
      {{8500, 6500, 4117}, 4},
  };

  for (std::size_t round = 0; round < waves.size(); ++round) {
    const auto& w = waves[round];
    const auto begin_t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(player.begin_scrub().ok());
    const auto begin_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - begin_t0)
                                .count();
    for (std::int64_t ms : w.points_ms) {
      ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(ms)).ok());
      std::this_thread::sleep_for(std::chrono::milliseconds(w.step_sleep_ms));
    }
    const std::int64_t target_ms = w.points_ms.back();
    const auto end_t0 = std::chrono::steady_clock::now();
    const mediaflow::core::Status end_st = player.end_scrub(std::chrono::milliseconds(target_ms));
    const auto end_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - end_t0)
                              .count();
    const auto snap_after_end = player.snapshot();

    const auto play_t0 = std::chrono::steady_clock::now();
    const mediaflow::core::Status play_st = player.play();
    const auto play_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - play_t0)
                               .count();
    const auto snap_after_play = player.snapshot();

    const std::size_t base_presented = surface.presented();
    const std::int64_t base_playhead_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(snap_after_play.playhead).count();

    std::int64_t frame1_ms = -1;
    std::int64_t frame3_ms = -1;
    std::int64_t head_move_ms = -1;
    for (int i = 0; i < 150; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - play_t0)
                               .count();
      const std::size_t cur_p = surface.presented();
      if (frame1_ms < 0 && cur_p >= base_presented + 1) frame1_ms = elapsed;
      if (frame3_ms < 0 && cur_p >= base_presented + 3) frame3_ms = elapsed;
      const auto cur_snap = player.snapshot();
      const auto cur_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(cur_snap.playhead).count();
      if (head_move_ms < 0 && cur_ms >= base_playhead_ms + 80) head_move_ms = elapsed;
      if (frame3_ms >= 0 && head_move_ms >= 0) break;
    }
    (void)begin_cost;
    (void)end_cost;
    (void)snap_after_end;
    (void)play_cost;

    ASSERT_TRUE(end_st.ok());
    ASSERT_TRUE(play_st.ok());
    EXPECT_TRUE(frame1_ms >= 0 && frame1_ms < 120);
    EXPECT_TRUE(frame3_ms >= 0 && frame3_ms < 250);
    EXPECT_TRUE(head_move_ms >= 0 && head_move_ms < 250);
    EXPECT_EQ(player.snapshot().state, mediaflow::core::TransportState::playing);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
  }

  ASSERT_TRUE(editor.detach_surface().ok());
}
