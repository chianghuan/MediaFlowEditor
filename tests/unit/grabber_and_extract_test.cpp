// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"
#include "mediaflow/editor/media_extract.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/editor/video_flow.hpp"
#include "mediaflow/ffmpeg/soft_image_decoder.hpp"
#include "mediaflow/ffmpeg/soft_image_encoder.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::AudioExportCodec;
using mediaflow::editor::AudioExtractFormat;
using mediaflow::editor::ContactSheetOptions;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::EditorTarget;
using mediaflow::editor::ExportConfig;
using mediaflow::editor::ExportState;
using mediaflow::editor::ExtractAudioOptions;
using mediaflow::editor::ExtractedFrameInfo;
using mediaflow::editor::FillMode;
using mediaflow::editor::FrameExtractMode;
using mediaflow::editor::GrabOptions;
using mediaflow::editor::GrabSaveOptions;
using mediaflow::editor::GrabSize;
using mediaflow::editor::KeyframeExtractOptions;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaKind;
using mediaflow::editor::MediaProbe;
using mediaflow::editor::PlayerConfig;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::VideoSurface;
using mediaflow::editor::extract_audio;
using mediaflow::editor::extract_contact_sheet;
using mediaflow::editor::extract_frame;
using mediaflow::editor::extract_keyframes;
using mediaflow::editor::probe_media;
using mediaflow::editor::resolve_grab_size;
using mediaflow::ffmpeg::FFmpegSoftImageDecoder;
using mediaflow::ffmpeg::FFmpegSoftImageEncoder;
using mediaflow::hal::ImageEncodeFormat;
using mediaflow::hal::ImageEncodeOptions;
using mediaflow::hal::ImageInput;
using mediaflow::hal::PixelFormat;
using mediaflow::platform::common::DesktopCpuRenderer;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* name) {
    path = std::filesystem::temp_directory_path() /
           (std::string("mediaflow_grab_test_") + name + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::filesystem::path data_path(const char* relative) {
  return std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests" / "data" / relative;
}

std::string read_text(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class FileAssetOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view /*asset_id*/, std::string_view resolved_path) override {
    if (!std::filesystem::exists(std::filesystem::path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return next_id_++;
  }

 private:
  SourceId next_id_ = 1;
};

class SimpleSurface final : public VideoSurface {
 public:
  SimpleSurface(std::uint32_t w, std::uint32_t h) : width_(w), height_(h) {}

  Status present(const mediaflow::core::VideoToken&, const mediaflow::core::FrameRef&) override {
    ++presented_;
    return {};
  }
  SurfaceInfo info() const override { return SurfaceInfo{width_, height_}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
  void on_flow_destroy() noexcept override {}

  std::uint64_t presented() const noexcept { return presented_; }

 private:
  std::uint32_t width_;
  std::uint32_t height_;
  DesktopCpuRenderer renderer_;
  std::uint64_t presented_ = 0;
};

}  // namespace

TEST(MediaProbe, ProbesVideoAudioAndImageMetadata) {
  const Expected<MediaProbe> video = probe_media(data_path("media-720p/BigBuckBunny-720p-av.mp4").string());
  ASSERT_TRUE(video.has_value());
  EXPECT_EQ(video.value().kind, MediaKind::video);
  EXPECT_TRUE(video.value().has_video());
  EXPECT_TRUE(video.value().has_audio());
  EXPECT_EQ(video.value().width, 1280U);
  EXPECT_EQ(video.value().height, 720U);
  EXPECT_TRUE(video.value().duration > std::chrono::seconds(5));
  EXPECT_TRUE(video.value().file_size_bytes > 0U);
  EXPECT_TRUE(video.value().video->fps.valid());
  EXPECT_TRUE(video.value().audio->sample_rate > 0U);
  EXPECT_TRUE(video.value().audio->channel_count > 0U);

  const Expected<MediaProbe> audio = probe_media(data_path("media-720p/bgm-11s.m4a").string());
  ASSERT_TRUE(audio.has_value());
  EXPECT_EQ(audio.value().kind, MediaKind::audio);
  EXPECT_FALSE(audio.value().has_video());
  EXPECT_TRUE(audio.value().has_audio());
  EXPECT_EQ(audio.value().width, 0U);
  EXPECT_EQ(audio.value().height, 0U);
  EXPECT_TRUE(audio.value().duration > std::chrono::seconds(5));
  EXPECT_TRUE(audio.value().audio->sample_rate > 0U);

  const Expected<MediaProbe> image = probe_media(data_path("media-720p/badge-overlay.png").string());
  ASSERT_TRUE(image.has_value());
  EXPECT_EQ(image.value().kind, MediaKind::image);
  EXPECT_TRUE(image.value().has_video());
  EXPECT_FALSE(image.value().has_audio());
  EXPECT_EQ(image.value().width, 360U);
  EXPECT_EQ(image.value().height, 110U);
  EXPECT_TRUE(image.value().video->has_alpha);
}

TEST(SoftImageEncoder, EncodesPngJpegBmpAndYuv420p) {
  TempDir dir("img_enc");
  // 4x4 BGRA 测试图（含半透明像素）
  std::vector<std::uint8_t> bgra(4U * 4U * 4U);
  for (std::size_t i = 0; i < 16U; ++i) {
    bgra[i * 4 + 0] = 30;
    bgra[i * 4 + 1] = 150;
    bgra[i * 4 + 2] = 220;
    bgra[i * 4 + 3] = (i == 0) ? 128 : 255;
  }

  ImageInput input;
  input.data = bgra.data();
  input.width = 4;
  input.height = 4;
  input.stride = 16;
  input.format = PixelFormat::bgra8;

  FFmpegSoftImageEncoder encoder;
  FFmpegSoftImageDecoder decoder;

  // PNG（校验透明通道无损往返）
  const std::filesystem::path png_path = dir.path / "out.png";
  ImageEncodeOptions png_opts;
  png_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(encoder.encode_to_file(input, png_path.string(), png_opts).ok());
  const auto dec_png = decoder.decode_file(png_path.string());
  ASSERT_TRUE(dec_png.has_value());
  EXPECT_EQ(dec_png.value().width, 4U);
  EXPECT_EQ(dec_png.value().height, 4U);
  EXPECT_EQ(dec_png.value().frame.as<std::uint8_t>()[3], 128U);

  // BMP
  const std::filesystem::path bmp_path = dir.path / "out.bmp";
  ImageEncodeOptions bmp_opts;
  bmp_opts.format = ImageEncodeFormat::bmp;
  ASSERT_TRUE(encoder.encode_to_file(input, bmp_path.string(), bmp_opts).ok());
  const auto dec_bmp = decoder.decode_file(bmp_path.string());
  ASSERT_TRUE(dec_bmp.has_value());
  EXPECT_EQ(dec_bmp.value().width, 4U);
  EXPECT_EQ(dec_bmp.value().height, 4U);

  // JPEG
  const std::filesystem::path jpg_path = dir.path / "out.jpg";
  ImageEncodeOptions jpg_opts;
  jpg_opts.format = ImageEncodeFormat::jpeg;
  jpg_opts.jpeg_quality = 92;
  ASSERT_TRUE(encoder.encode_to_file(input, jpg_path.string(), jpg_opts).ok());
  const auto dec_jpg = decoder.decode_file(jpg_path.string());
  ASSERT_TRUE(dec_jpg.has_value());
  EXPECT_EQ(dec_jpg.value().width, 4U);
  EXPECT_EQ(dec_jpg.value().height, 4U);

  // YUV420P 原始字节流（4*4*3/2 = 24 字节）
  const std::filesystem::path yuv_path = dir.path / "out.yuv";
  ImageEncodeOptions yuv_opts;
  yuv_opts.format = ImageEncodeFormat::yuv420p;
  ASSERT_TRUE(encoder.encode_to_file(input, yuv_path.string(), yuv_opts).ok());
  EXPECT_EQ(std::filesystem::file_size(yuv_path), std::uintmax_t{24});
}

TEST(Grabber, ResolvesRequestedDimensionsWithAspectFitAndEvenAlignment) {
  // 0x0 -> 沿用 canvas
  const GrabSize s0 = resolve_grab_size(0, 0, 1280, 720, false);
  EXPECT_EQ(s0.width, 1280U);
  EXPECT_EQ(s0.height, 720U);

  // 宽指定、高为 0 -> 按 canvas 比例推导高
  const GrabSize s1 = resolve_grab_size(640, 0, 1280, 720, false);
  EXPECT_EQ(s1.width, 640U);
  EXPECT_EQ(s1.height, 360U);

  // 宽为 0、高指定 -> 按 canvas 比例推导宽
  const GrabSize s2 = resolve_grab_size(0, 360, 1280, 720, false);
  EXPECT_EQ(s2.width, 640U);
  EXPECT_EQ(s2.height, 360U);

  // 双边指定 -> 原样保留（渲染时按 FillMode::aspect_fit 留黑边适配）
  const GrabSize s3 = resolve_grab_size(300, 300, 1280, 720, false);
  EXPECT_EQ(s3.width, 300U);
  EXPECT_EQ(s3.height, 300U);

  // YUV 偶数对齐
  const GrabSize s4 = resolve_grab_size(321, 0, 1280, 720, true);
  EXPECT_EQ(s4.width % 2U, 0U);
  EXPECT_EQ(s4.height % 2U, 0U);
}

TEST(Grabber, CapturesMultiTrackDraftInPngBmpYuvAndContactSheet) {
  TempDir dir("grab_draft");
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  ASSERT_TRUE(std::filesystem::exists(draft_file));

  FileAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{draft_file.parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());
  ASSERT_TRUE(editor.attach_grabber().ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::grabber);
  EXPECT_TRUE(editor.grabber().active());

  // 1) 0x0 默认沿用 canvas 输出 PNG，并验证画面非全黑（确保 active_tracks 已正确驱动渲染）
  const auto raw_frame = editor.grabber().grab(std::chrono::milliseconds(1000));
  ASSERT_TRUE(raw_frame.has_value());
  EXPECT_EQ(raw_frame.value().width, 1280U);
  EXPECT_EQ(raw_frame.value().height, 720U);
  std::uint64_t non_black_pixels = 0;
  for (std::size_t i = 0; i < raw_frame.value().pixels.size(); i += 4U) {
    if (raw_frame.value().pixels[i] > 10U || raw_frame.value().pixels[i + 1] > 10U ||
        raw_frame.value().pixels[i + 2] > 10U) {
      ++non_black_pixels;
    }
  }
  EXPECT_TRUE(non_black_pixels > 10000U);

  const std::filesystem::path png_out = dir.path / "full.png";
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(1000), png_out.string()).ok());
  const auto p_png = probe_media(png_out.string());
  ASSERT_TRUE(p_png.has_value());
  EXPECT_EQ(p_png.value().width, 1280U);
  EXPECT_EQ(p_png.value().height, 720U);

  // 2) 宽为 0、高为 360 -> 自动 aspect fit 推出 640x360 BMP
  const std::filesystem::path bmp_out = dir.path / "half.bmp";
  GrabSaveOptions bmp_opts;
  bmp_opts.grab.width = 0;
  bmp_opts.grab.height = 360;
  bmp_opts.format = ImageEncodeFormat::bmp;
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(2000), bmp_out.string(), bmp_opts).ok());
  const auto p_bmp = probe_media(bmp_out.string());
  ASSERT_TRUE(p_bmp.has_value());
  EXPECT_EQ(p_bmp.value().width, 640U);
  EXPECT_EQ(p_bmp.value().height, 360U);

  // 3) 宽为 320、高为 0 -> 自动推出 320x180 YUV420P（精确 86400 字节）
  const std::filesystem::path yuv_out = dir.path / "thumb.yuv";
  GrabSaveOptions yuv_opts;
  yuv_opts.grab.width = 320;
  yuv_opts.grab.height = 0;
  yuv_opts.format = ImageEncodeFormat::yuv420p;
  ASSERT_TRUE(editor.grabber().save(std::chrono::milliseconds(2500), yuv_out.string(), yuv_opts).ok());
  EXPECT_EQ(std::filesystem::file_size(yuv_out), std::uintmax_t{320U * 180U * 3U / 2U});

  // 4) 2x2 Contact Sheet 网格拼图（含时间码）
  const std::filesystem::path sheet_out = dir.path / "sheet.jpg";
  ContactSheetOptions sheet_opts;
  sheet_opts.columns = 2;
  sheet_opts.rows = 2;
  sheet_opts.cell_width = 320;
  sheet_opts.cell_height = 0;  // 推出 320x180
  sheet_opts.padding = 4;
  sheet_opts.draw_timecode = true;
  sheet_opts.format = ImageEncodeFormat::jpeg;
  ASSERT_TRUE(editor.grabber().save_contact_sheet(sheet_out.string(), sheet_opts).ok());
  const auto p_sheet = probe_media(sheet_out.string());
  ASSERT_TRUE(p_sheet.has_value());
  EXPECT_EQ(p_sheet.value().width, 2U * 320U + 3U * 4U);
  EXPECT_EQ(p_sheet.value().height, 2U * 180U + 3U * 4U);
}

TEST(Grabber, RetargetPlayerToGrabberAndBackRestoresPlayheadBookmark) {
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  ASSERT_TRUE(std::filesystem::exists(draft_file));

  // Surface 声明在 Editor 之前，确保析构顺序安全。
  SimpleSurface surface(1280, 720);
  FileAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{draft_file.parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());

  ASSERT_TRUE(editor.attach_surface(surface, nullptr, PlayerConfig{}).ok());
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(1500)).ok());
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(1500));

  // 原位切换到 grabber 抽两帧（移动底层 Reader 游标到 4000ms）。
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::grabber);
  const auto frame = editor.grabber().grab(std::chrono::milliseconds(4000), GrabOptions{320, 0});
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame.value().width, 320U);
  EXPECT_EQ(frame.value().height, 180U);

  // 原位切回 player：自动恢复离开前记录的 1500ms 播放头。
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{}).ok());
  EXPECT_EQ(editor.current_target(), EditorTarget::player);
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(1500));

  // 再验证 0ms 书签切走后切回也能正确复位到 0ms。
  ASSERT_TRUE(editor.player().seek(std::chrono::milliseconds(0)).ok());
  ASSERT_TRUE(editor.retarget_to_grabber().ok());
  ASSERT_TRUE(editor.grabber().grab(std::chrono::milliseconds(3000), GrabOptions{160, 0}).has_value());
  ASSERT_TRUE(editor.retarget_to_player(surface, nullptr, PlayerConfig{}).ok());
  EXPECT_EQ(editor.player().snapshot().playhead, std::chrono::milliseconds(0));
}

TEST(MediaExtract, ExtractsSingleAssetAudioWavM4aAndTimelineWavExport) {
  TempDir dir("extract_av");
  const std::string src_av = data_path("media-720p/BigBuckBunny-720p-av.mp4").string();

  // 1) 单素材抽音为 16kHz 单声道 WAV（ASR 友好格式，裁剪 [1s, 3s]）
  const std::filesystem::path wav_out = dir.path / "asr_16k.wav";
  ExtractAudioOptions wav_opts;
  wav_opts.format = AudioExtractFormat::wav_pcm_s16le;
  wav_opts.sample_rate = 16000;
  wav_opts.channel_count = 1;
  wav_opts.start = std::chrono::seconds(1);
  wav_opts.end = std::chrono::seconds(3);
  ASSERT_TRUE(extract_audio(src_av, wav_out.string(), wav_opts).ok());
  const auto p_wav = probe_media(wav_out.string());
  ASSERT_TRUE(p_wav.has_value());
  EXPECT_EQ(p_wav.value().kind, MediaKind::audio);
  ASSERT_TRUE(p_wav.value().has_audio());
  EXPECT_EQ(p_wav.value().audio->sample_rate, 16000U);
  EXPECT_EQ(p_wav.value().audio->channel_count, 1U);
  EXPECT_TRUE(p_wav.value().duration >= std::chrono::milliseconds(1500));

  // 2) 单素材抽音为 M4A (AAC)
  const std::filesystem::path m4a_out = dir.path / "audio.m4a";
  ExtractAudioOptions m4a_opts;
  m4a_opts.format = AudioExtractFormat::m4a_aac;
  m4a_opts.sample_rate = 48000;
  m4a_opts.channel_count = 2;
  m4a_opts.start = std::chrono::seconds(0);
  m4a_opts.end = std::chrono::seconds(2);
  ASSERT_TRUE(extract_audio(src_av, m4a_out.string(), m4a_opts).ok());
  const auto p_m4a = probe_media(m4a_out.string());
  ASSERT_TRUE(p_m4a.has_value());
  EXPECT_EQ(p_m4a.value().kind, MediaKind::audio);
  ASSERT_TRUE(p_m4a.value().has_audio());
  EXPECT_EQ(p_m4a.value().audio->codec_name, std::string("aac"));

  // 3) 单素材单帧抽帧与网格拼图
  const std::filesystem::path frame_out = dir.path / "single.png";
  GrabSaveOptions f_opts;
  f_opts.grab.width = 320;
  f_opts.grab.height = 0;
  f_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(extract_frame(src_av, std::chrono::seconds(1), frame_out.string(), f_opts).ok());
  const auto p_frame = probe_media(frame_out.string());
  ASSERT_TRUE(p_frame.has_value());
  EXPECT_EQ(p_frame.value().width, 320U);
  EXPECT_EQ(p_frame.value().height, 180U);

  const std::filesystem::path sheet_out = dir.path / "asset_sheet.jpg";
  ContactSheetOptions cs_opts;
  cs_opts.columns = 2;
  cs_opts.rows = 1;
  cs_opts.cell_width = 240;
  ASSERT_TRUE(extract_contact_sheet(src_av, sheet_out.string(), cs_opts).ok());
  EXPECT_TRUE(std::filesystem::exists(sheet_out));
  EXPECT_TRUE(std::filesystem::file_size(sheet_out) > 0U);

  // 4) 时间线纯音频 WAV 导出（MediaFlowExporter video.enabled=false, format="wav", 16kHz mono）
  const std::filesystem::path draft_file = data_path("drafts/12-preview-image-overlay-720p.json");
  FileAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{draft_file.parent_path().string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(read_text(draft_file)).ok());

  const std::filesystem::path timeline_wav = dir.path / "timeline_mix.wav";
  ExportConfig cfg{};
  cfg.output_path = timeline_wav.string();
  cfg.container.format = "wav";
  cfg.video.enabled = false;
  cfg.audio.enabled = true;
  cfg.audio.codec = AudioExportCodec::pcm_s16le;
  cfg.audio.sample_rate = 16000;
  cfg.audio.channel_count = 1;
  cfg.export_in = std::chrono::seconds(0);
  cfg.export_out = std::chrono::seconds(2);
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());
  ASSERT_TRUE(editor.exporter().start().ok());
  ASSERT_TRUE(editor.exporter().wait().ok());
  EXPECT_EQ(editor.exporter().snapshot().state, ExportState::completed);
  EXPECT_EQ(editor.exporter().snapshot().progress, 1.0);
  const auto p_tl_wav = probe_media(timeline_wav.string());
  ASSERT_TRUE(p_tl_wav.has_value());
  EXPECT_EQ(p_tl_wav.value().kind, MediaKind::audio);
  EXPECT_EQ(p_tl_wav.value().audio->sample_rate, 16000U);
  EXPECT_EQ(p_tl_wav.value().audio->channel_count, 1U);
}

TEST(MediaExtract, KeyframeOnlyModesExtractAllKeyframesAndNearestKeyframeFast) {
  TempDir dir("keyframe_only");
  // Sintel-720p.mp4 共有 6 个关键帧（0.00, 2.42, 3.67, 4.92, 6.96, 8.25s）。
  const std::string sintel = data_path("media-720p/Sintel-720p.mp4").string();

  // 1) 全关键帧扫描导出（跳过全部 P/B 帧）
  KeyframeExtractOptions kf_opts;
  kf_opts.save.grab.width = 320;
  kf_opts.save.grab.height = 0;
  kf_opts.save.format = ImageEncodeFormat::jpeg;
  kf_opts.min_interval = std::chrono::milliseconds(500);
  kf_opts.max_frames = 32;
  const Expected<std::vector<ExtractedFrameInfo>> all_kf =
      extract_keyframes(sintel, (dir.path / "all_kf").string(), "kf_", kf_opts);
  ASSERT_TRUE(all_kf.has_value());
  EXPECT_EQ(all_kf.value().size(), std::size_t{6});
  for (std::size_t i = 0; i < all_kf.value().size(); ++i) {
    EXPECT_TRUE(std::filesystem::exists(all_kf.value()[i].path));
    EXPECT_EQ(all_kf.value()[i].width, 320U);
    EXPECT_EQ(all_kf.value()[i].height, 180U);
    if (i > 0) {
      EXPECT_TRUE(all_kf.value()[i].pts > all_kf.value()[i - 1].pts);
    }
  }

  // 2) 验证 min_interval 与 max_frames 防爆上限生效
  KeyframeExtractOptions capped_opts = kf_opts;
  capped_opts.min_interval = std::chrono::seconds(3);
  capped_opts.max_frames = 2;
  const Expected<std::vector<ExtractedFrameInfo>> capped_kf =
      extract_keyframes(sintel, (dir.path / "capped_kf").string(), "kf_", capped_opts);
  ASSERT_TRUE(capped_kf.has_value());
  EXPECT_EQ(capped_kf.value().size(), std::size_t{2});
  EXPECT_TRUE(capped_kf.value()[1].pts - capped_kf.value()[0].pts >= std::chrono::seconds(3));

  // 3) nearest_keyframe 单帧与网格拼图模式
  const std::filesystem::path near_png = dir.path / "nearest.png";
  GrabSaveOptions near_opts;
  near_opts.grab.width = 0;
  near_opts.grab.height = 240;
  near_opts.format = ImageEncodeFormat::png;
  ASSERT_TRUE(extract_frame(sintel, std::chrono::seconds(4), near_png.string(), near_opts,
                            FrameExtractMode::nearest_keyframe)
                  .ok());
  const auto p_near = probe_media(near_png.string());
  ASSERT_TRUE(p_near.has_value());
  EXPECT_EQ(p_near.value().height, 240U);

  const std::filesystem::path near_sheet = dir.path / "nearest_sheet.jpg";
  ContactSheetOptions cs_opts;
  cs_opts.columns = 3;
  cs_opts.rows = 2;
  cs_opts.cell_width = 240;
  cs_opts.draw_timecode = true;
  ASSERT_TRUE(extract_contact_sheet(sintel, near_sheet.string(), cs_opts,
                                    FrameExtractMode::nearest_keyframe)
                  .ok());
  const auto p_sheet = probe_media(near_sheet.string());
  ASSERT_TRUE(p_sheet.has_value());
  EXPECT_TRUE(p_sheet.value().width > 700U);
}

TEST(VideoFlow, SameGopForwardSeekSkipsReaderSeekAndDecoderFlush) {
  const std::filesystem::path bbb = data_path("media-720p/BigBuckBunny-720p.mp4");
  ASSERT_TRUE(std::filesystem::exists(bbb));

  mediaflow::editor::PlayerContent content;
  content.canvas_width = 1280;
  content.canvas_height = 720;
  content.duration = std::chrono::seconds(10);
  content.sources[1] = mediaflow::editor::SourceEntry{bbb.string()};
  content.track_kinds[1] = mediaflow::editor::TrackKind::video;
  mediaflow::core::Clip clip;
  clip.id = 1;
  clip.track = 1;
  clip.source = 1;
  clip.timeline_start = std::chrono::nanoseconds::zero();
  clip.source_in = std::chrono::nanoseconds::zero();
  clip.source_out = std::chrono::seconds(10);
  clip.speed = 1.0;
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());

  mediaflow::editor::EditorRuntime runtime(mediaflow::core::RationalFps{24, 1});
  DesktopCpuRenderer renderer;
  mediaflow::editor::VideoFlow video(runtime, renderer);

  struct NullCommitter final : public mediaflow::core::IFrameCommitter {
    mediaflow::core::FrameRef last;
    Status commit(const mediaflow::core::VideoToken& /*token*/,
                  const mediaflow::core::FrameRef& frame) override {
      last = frame;
      return {};
    }
  } committer;

  ASSERT_TRUE(video.compile(content).ok());
  ASSERT_TRUE(video.attach_export_sink(committer).ok());

  mediaflow::core::EpochSource epochs;
  mediaflow::core::TokenId token_id = 1;

  auto seek_and_decode = [&](std::chrono::nanoseconds pts) {
    const std::uint64_t epoch = epochs.advance();
    video.quiesce(epoch, pts);
    ASSERT_TRUE(video.position_sources(epoch, pts).ok());
    ASSERT_TRUE(video.reset_local(epoch, pts).ok());
    video.resume(epoch);

    const mediaflow::core::TokenId id = token_id++;
    ASSERT_TRUE(video.export_sink() != nullptr);
    video.export_sink()->resume(id, std::chrono::nanoseconds::zero(), false);

    committer.last.reset();
    mediaflow::core::VideoToken token;
    token.context.id = id;
    token.context.epoch = epoch;
    token.context.speed = 1.0;
    token.context.output_kind = mediaflow::core::OutputKind::export_;
    token.context.cancel = epochs.view();
    token.timeline_ts = pts;
    token.clip_plan = true;
    token.clips = mediaflow::core::resolve_clip_requests(content.timeline, pts);
    token.active_tracks.push_back(1);

    const mediaflow::core::VideoResult res =
        mediaflow::core::sync_wait(video.flow().execute(token));
    ASSERT_EQ(res.status, mediaflow::core::StageStatus::ok);
    ASSERT_TRUE(committer.last.valid());
  };

  // BigBuckBunny-720p.mp4 关键帧位于 0.000s / 4.167s / 8.333s。
  // 1) 首帧 1.0s：执行初始定位。
  seek_and_decode(std::chrono::milliseconds(1000));
  const std::uint64_t seeks_after_1s = video.total_reader_seeks();
  const std::uint64_t flushes_after_1s = video.total_decoder_flushes();

  // 2) 同 GOP 内正向 seek 1.0s -> 2.5s -> 3.8s（跨度 2.8s > 2s，仍在第 1 个 GOP 内）：
  //    零额外 reader seek、零 decoder flush！
  seek_and_decode(std::chrono::milliseconds(2500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s);

  seek_and_decode(std::chrono::milliseconds(3800));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s);

  // 3) 跨 GOP 正向 seek 3.8s -> 5.0s（仅差 1.2s 但跨越 4.167s 关键帧）：
  //    立即硬 seek 直跳 4.167s 关键帧并 flush 1 次。
  seek_and_decode(std::chrono::milliseconds(5000));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s + 1U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s + 1U);

  // 4) 反向 seek 5.0s -> 1.5s：必须硬 seek + flush 1 次。
  seek_and_decode(std::chrono::milliseconds(1500));
  EXPECT_EQ(video.total_reader_seeks(), seeks_after_1s + 2U);
  EXPECT_EQ(video.total_decoder_flushes(), flushes_after_1s + 2U);

  video.shutdown();
}
