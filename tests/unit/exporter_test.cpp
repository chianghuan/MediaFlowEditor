// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/exporter.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::RationalFps;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::core::TransportState;
using mediaflow::core::VideoToken;
using mediaflow::core::sync_wait;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::EditorTarget;
using mediaflow::editor::ExportConfig;
using mediaflow::editor::ExportSize;
using mediaflow::editor::ExportSnapshot;
using mediaflow::editor::ExportState;
using mediaflow::editor::FillMode;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowExporter;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::PlayerConfig;
using mediaflow::editor::ResolutionPreset;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::VideoSurface;
using mediaflow::editor::resolve_export_size;
using mediaflow::ffmpeg::ContainerInfo;
using mediaflow::ffmpeg::EncodedPacket;
using mediaflow::ffmpeg::FFmpegSoftVideoDecoder;
using mediaflow::ffmpeg::MediaStreamReader;
using mediaflow::ffmpeg::StreamKind;

class SimpleOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view path) override {
    if (!std::filesystem::exists(std::filesystem::path(path))) {
      return ErrorCode::container_open_failed;
    }
    return ++next_id_;
  }

 private:
  SourceId next_id_ = 0;
};

class SimpleSurface final : public VideoSurface {
 public:
  Status present(const VideoToken&, const mediaflow::core::FrameRef&) override {
    presented_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  SurfaceInfo info() const override { return SurfaceInfo{320, 180}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
  void on_pipeline_destroy() noexcept override {
    renderer_.release_resources();
    destroyed_.fetch_add(1, std::memory_order_relaxed);
  }
  std::size_t presented() const noexcept { return presented_.load(std::memory_order_relaxed); }

 private:
  mediaflow::platform::common::DesktopCpuRenderer renderer_;
  std::atomic<std::size_t> presented_{0};
  std::atomic<std::size_t> destroyed_{0};
};

std::optional<std::filesystem::path> find_clip_a() {
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data/media/clip-a.mp4"),
      std::filesystem::path("../tests/data/media/clip-a.mp4"),
      std::filesystem::path("../../tests/data/media/clip-a.mp4"),
  };
  for (const auto& c : candidates) {
    if (std::filesystem::exists(c)) {
      return std::filesystem::absolute(c);
    }
  }
  return std::nullopt;
}

std::string make_draft(const std::string& filename, std::uint32_t canvas_w, std::uint32_t canvas_h,
                       std::int64_t duration_ms) {
  return R"json({"version":1,"canvas":{"width":)json" + std::to_string(canvas_w) +
         R"json(,"height":)json" + std::to_string(canvas_h) +
         R"json(},"assets":[{"id":"a1","path":")json" + filename +
         R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"video","asset":"a1","layer":0,"timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

std::filesystem::path temp_output_dir() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "mediaflow_exporter_tests";
  std::filesystem::create_directories(dir);
  return dir;
}

struct DecodedSummary {
  std::size_t video_frames = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool has_audio_stream = false;
};

DecodedSummary inspect_mp4(const std::filesystem::path& mp4) {
  DecodedSummary summary;
  MediaStreamReader reader;
  Expected<ContainerInfo> opened = reader.open(mp4.string());
  if (!opened) {
    return summary;
  }
  const mediaflow::ffmpeg::StreamInfo* video = nullptr;
  for (const auto& s : opened.value().streams) {
    if (s.kind == StreamKind::video) {
      video = &s;
    } else if (s.kind == StreamKind::audio) {
      summary.has_audio_stream = true;
    }
  }
  if (video == nullptr) {
    return summary;
  }
  FFmpegSoftVideoDecoder decoder;
  mediaflow::hal::DecoderConfig cfg;
  cfg.selected_capabilities = decoder.query_capabilities();
  cfg.selected_capabilities.codec = video->video.codec_name;
  cfg.width = video->video.width;
  cfg.height = video->video.height;
  cfg.parameter_sets = video->video.parameter_sets;
  if (!decoder.configure(cfg).ok()) {
    return summary;
  }
  VideoToken token;
  auto drain = [&]() {
    for (;;) {
      Expected<mediaflow::hal::DecodedFrame> f = sync_wait(decoder.retrieve(token));
      if (!f) {
        break;
      }
      summary.width = f.value().width;
      summary.height = f.value().height;
      ++summary.video_frames;
    }
  };
  for (;;) {
    Expected<EncodedPacket> pkt = sync_wait(reader.next_packet(StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        drain();
      }
      break;
    }
    if (!decoder.submit_packet(pkt.value()).ok()) {
      return summary;
    }
    drain();
  }
  return summary;
}

}  // namespace

TEST(MediaFlowExporter, ResolveExportSizeHandlesLandscapeAndPortrait) {
  const ExportSize land1080 = resolve_export_size(ResolutionPreset::p1080, 1280, 720);
  EXPECT_EQ(land1080.width, std::uint32_t{1920});
  EXPECT_EQ(land1080.height, std::uint32_t{1080});

  const ExportSize port1080 = resolve_export_size(ResolutionPreset::p1080, 720, 1280);
  EXPECT_EQ(port1080.width, std::uint32_t{1080});
  EXPECT_EQ(port1080.height, std::uint32_t{1920});

  const ExportSize match_odd = resolve_export_size(ResolutionPreset::match_canvas, 321, 181);
  EXPECT_EQ(match_odd.width, std::uint32_t{320});
  EXPECT_EQ(match_odd.height, std::uint32_t{180});
}

TEST(MediaFlowExporter, HeadlessExportUsesCanvasSizeAndDefault30FpsAndReportsOne) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  SimpleOpener opener;
  EditorConfig ed_cfg;
  ed_cfg.resource_root = clip->parent_path().string();
  ed_cfg.asset_opener = &opener;
  auto created = MediaFlowEditor::create(ed_cfg);
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();

  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 500)).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::none);

  const std::filesystem::path out_mp4 = temp_output_dir() / "headless_default.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::fast;
  // 不指定 width/height（默认沿用 canvas 320x180），不指定 fps（默认 30/1）。

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::exporter);

  std::mutex mtx;
  std::vector<ExportSnapshot> progress_events;
  MediaFlowExporter& exporter = editor.exporter();
  ASSERT_TRUE(exporter.start([&](const ExportSnapshot& s) {
                        std::lock_guard<std::mutex> lock(mtx);
                        progress_events.push_back(s);
                      })
                  .ok());
  ASSERT_TRUE(exporter.wait().ok());

  const ExportSnapshot final_snap = exporter.snapshot();
  EXPECT_TRUE(final_snap.state == ExportState::completed);
  EXPECT_EQ(final_snap.progress, 1.0);
  EXPECT_EQ(final_snap.committed_frames, std::uint64_t{15});
  EXPECT_EQ(final_snap.total_frames, std::uint64_t{15});
  EXPECT_TRUE(final_snap.bytes_written > 0);
  EXPECT_FALSE(final_snap.active_video_backend.empty());
  ASSERT_FALSE(progress_events.empty());
  EXPECT_EQ(progress_events.back().progress, 1.0);
  EXPECT_TRUE(progress_events.back().state == ExportState::completed);

  const DecodedSummary decoded = inspect_mp4(out_mp4);
  EXPECT_EQ(decoded.video_frames, std::size_t{15});
  EXPECT_EQ(decoded.width, std::uint32_t{320});
  EXPECT_EQ(decoded.height, std::uint32_t{180});

  std::filesystem::remove(out_mp4, ec);
}

TEST(MediaFlowExporter, PreEncodeResampleWithFillModeAndCustom24Fps) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  SimpleOpener opener;
  auto created = MediaFlowEditor::create(EditorConfig{clip->parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 500)).ok());

  const std::filesystem::path out_mp4 = temp_output_dir() / "resample_24fps.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.width = 240;
  exp_cfg.video.height = 240;
  exp_cfg.video.fill_mode = FillMode::aspect_fill;
  exp_cfg.video.fps = RationalFps{24, 1};
  exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::fast;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());

  const DecodedSummary decoded = inspect_mp4(out_mp4);
  EXPECT_EQ(decoded.video_frames, std::size_t{12});  // 500ms @ 24fps = 12 frames
  EXPECT_EQ(decoded.width, std::uint32_t{240});
  EXPECT_EQ(decoded.height, std::uint32_t{240});

  std::filesystem::remove(out_mp4, ec);
}

TEST(MediaFlowExporter, CancelCleansStagingFileAndPreservesExistingTargetFile) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  const std::filesystem::path out_mp4 = temp_output_dir() / "cancel_preserve.mp4";
  {
    std::ofstream existing(out_mp4, std::ios::binary | std::ios::trunc);
    existing << "ORIGINAL_GOOD_FILE";
  }

  SimpleOpener opener;
  auto created = MediaFlowEditor::create(EditorConfig{clip->parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 2000)).ok());

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{60, 1};
  exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::balanced;

  ASSERT_TRUE(editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  // 立即取消：验证原子暂存策略不破坏原有同名目标文件，且不遗留 .part 文件。
  const Status cancelled = editor.exporter().cancel();
  EXPECT_TRUE(cancelled.error() == ErrorCode::cancelled || cancelled.ok());

  if (editor.exporter().snapshot().state == ExportState::cancelled) {
    std::ifstream check(out_mp4, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(check)),
                        std::istreambuf_iterator<char>());
    EXPECT_EQ(content, std::string("ORIGINAL_GOOD_FILE"));
  }

  // 检查目录中无残留的 cancel_preserve.mp4.mf_*.part 临时文件。
  for (const auto& entry : std::filesystem::directory_iterator(temp_output_dir())) {
    const std::string name = entry.path().filename().string();
    EXPECT_TRUE(name.find("cancel_preserve.mp4.mf_") == std::string::npos);
  }

  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);
}

TEST(MediaFlowExporter, RetargetPreservesStableFacadesAndRestoresPreviewBookmark) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  SimpleSurface surface;
  SimpleOpener opener;
  auto created = MediaFlowEditor::create(EditorConfig{clip->parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 800)).ok());

  // 提前缓存终身稳定门面引用：跨 retarget 必须保持地址与引用合法（零 UAF）。
  MediaFlowPlayer& player_ref = editor.player();
  MediaFlowExporter& exporter_ref = editor.exporter();
  EXPECT_FALSE(player_ref.active());
  EXPECT_EQ(player_ref.play().error(), ErrorCode::not_ready);
  EXPECT_EQ(exporter_ref.start().error(), ErrorCode::not_ready);

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(player_ref.active());
  ASSERT_TRUE(player_ref.seek(std::chrono::milliseconds(300)).ok());

  const std::filesystem::path out_mp4 = temp_output_dir() / "retarget_roundtrip.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{30, 1};
  exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::fast;

  // Player -> Exporter：原 player_ref 仍可安全读 snapshot，但不可播控。
  ASSERT_TRUE(editor.retarget_to_exporter(exp_cfg).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::exporter);
  EXPECT_FALSE(player_ref.active());
  EXPECT_EQ(player_ref.play().error(), ErrorCode::not_ready);
  EXPECT_EQ(player_ref.snapshot().playhead.count(), static_cast<std::int64_t>(300'000'000));

  ASSERT_TRUE(exporter_ref.start().ok());
  ASSERT_TRUE(exporter_ref.wait().ok());
  EXPECT_EQ(exporter_ref.snapshot().progress, 1.0);
  EXPECT_EQ(inspect_mp4(out_mp4).video_frames, std::size_t{24});

  // Exporter -> Player：原 exporter_ref 保留终态快照但不可再 start；原 player_ref 自动激活并恢复 300ms 书签。
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{RationalFps{30, 1}}).ok());
  EXPECT_TRUE(editor.current_target() == EditorTarget::player);
  EXPECT_FALSE(exporter_ref.active());
  EXPECT_EQ(exporter_ref.start().error(), ErrorCode::not_ready);
  EXPECT_TRUE(exporter_ref.snapshot().state == ExportState::completed);
  EXPECT_EQ(exporter_ref.snapshot().progress, 1.0);

  EXPECT_TRUE(player_ref.active());
  EXPECT_EQ(player_ref.snapshot().playhead.count(), static_cast<std::int64_t>(300'000'000));
  ASSERT_TRUE(player_ref.play().ok());
  ASSERT_TRUE(editor.release_resources().ok());

  std::filesystem::remove(out_mp4, ec);
}

TEST(MediaFlowExporter, CloneSupportsConcurrentPreviewAndBackgroundExport) {
  const std::optional<std::filesystem::path> clip = find_clip_a();
  ASSERT_TRUE(clip.has_value());

  SimpleSurface surface;
  SimpleOpener opener;
  auto created = MediaFlowEditor::create(EditorConfig{clip->parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(make_draft(clip->filename().string(), 320, 180, 600)).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  ASSERT_TRUE(editor.player().play().ok());

  // 轻量克隆：原编辑器继续预览播放，克隆体在后台以不同帧率独立导出。
  auto cloned = editor.clone();
  ASSERT_TRUE(cloned.has_value());
  MediaFlowEditor& bg_editor = *cloned.value();
  EXPECT_TRUE(bg_editor.current_target() == EditorTarget::none);
  EXPECT_TRUE(bg_editor.loaded());

  const std::filesystem::path out_mp4 = temp_output_dir() / "clone_parallel.mp4";
  std::error_code ec;
  std::filesystem::remove(out_mp4, ec);

  ExportConfig exp_cfg;
  exp_cfg.output_path = out_mp4.string();
  exp_cfg.video.fps = RationalFps{20, 1};
  exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::fast;
  ASSERT_TRUE(bg_editor.attach_exporter(exp_cfg).ok());
  ASSERT_TRUE(bg_editor.exporter().start().ok());
  ASSERT_TRUE(bg_editor.exporter().wait().ok());
  EXPECT_EQ(bg_editor.exporter().snapshot().progress, 1.0);
  EXPECT_EQ(inspect_mp4(out_mp4).video_frames, std::size_t{12});

  EXPECT_TRUE(editor.current_target() == EditorTarget::player);
  ASSERT_TRUE(editor.detach_surface().ok());

  std::filesystem::remove(out_mp4, ec);
}
