// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

#include "mediaflow/core/error.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/editor/grabber.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/ffmpeg/display_orientation.hpp"
#include "mediaflow/ffmpeg/soft_image_decoder.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::RationalFps;
using mediaflow::core::SourceId;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::ExportConfig;
using mediaflow::editor::GrabOptions;
using mediaflow::editor::GrabbedFrame;
using mediaflow::editor::GrabberConfig;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaProbe;
using mediaflow::ffmpeg::DisplayGeometry;
using mediaflow::ffmpeg::DisplayOrientation;
using mediaflow::ffmpeg::FFmpegSoftImageDecoder;
using mediaflow::ffmpeg::compute_display_geometry;
using mediaflow::ffmpeg::parse_display_matrix;
using mediaflow::ffmpeg::resolve_stream_orientation;

struct Rgb {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
};

constexpr Rgb kRed{230, 20, 20};
constexpr Rgb kGreen{20, 220, 20};
constexpr Rgb kBlue{20, 20, 230};
constexpr Rgb kYellow{230, 230, 20};

class TestOpener final : public AssetOpener {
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

std::filesystem::path temp_dir() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "mediaflow_display_orientation_tests";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

std::string make_video_draft(const std::string& filename, std::uint32_t canvas_w,
                             std::uint32_t canvas_h, std::int64_t duration_ms) {
  return std::string(R"json({"canvas":{"width":)json") + std::to_string(canvas_w) +
         R"json(,"height":)json" + std::to_string(canvas_h) +
         R"json(},"assets":[{"id":"a","path":")json" + filename +
         R"json("}],"tracks":[{"id":"t1","kind":"video","clips":[{"type":"video",)json"
         R"json("asset":"a","timeline":{"start":0,"end":)json" +
         std::to_string(duration_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(duration_ms) + R"json(}}]}]})json";
}

// 构造四象限纯色图（左上红、右上绿、左下蓝、右下黄）的 YUV420p 帧。
void fill_quadrants_yuv420p(AVFrame* frame) {
  const int w = frame->width;
  const int h = frame->height;
  auto rgb_to_yuv = [](Rgb c, std::uint8_t& y, std::uint8_t& u, std::uint8_t& v) {
    const double r = c.r;
    const double g = c.g;
    const double b = c.b;
    const double yv = 16.0 + 0.183 * r + 0.614 * g + 0.062 * b;
    const double uv = 128.0 - 0.101 * r - 0.339 * g + 0.439 * b;
    const double vv = 128.0 + 0.439 * r - 0.399 * g - 0.040 * b;
    y = static_cast<std::uint8_t>(std::clamp(std::llround(yv), 16LL, 235LL));
    u = static_cast<std::uint8_t>(std::clamp(std::llround(uv), 16LL, 240LL));
    v = static_cast<std::uint8_t>(std::clamp(std::llround(vv), 16LL, 240LL));
  };
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const bool right = (x >= w / 2);
      const bool bottom = (y >= h / 2);
      const Rgb color = !bottom ? (!right ? kRed : kGreen) : (!right ? kBlue : kYellow);
      std::uint8_t cy = 0;
      std::uint8_t cu = 0;
      std::uint8_t cv = 0;
      rgb_to_yuv(color, cy, cu, cv);
      frame->data[0][y * frame->linesize[0] + x] = cy;
      if ((x & 1) == 0 && (y & 1) == 0) {
        frame->data[1][(y / 2) * frame->linesize[1] + (x / 2)] = cu;
        frame->data[2][(y / 2) * frame->linesize[2] + (x / 2)] = cv;
      }
    }
  }
}

// 构造符合 ISO/IEC 14496-12 行向量约定的 DisplayMatrix：先水平翻转，再顺时针旋转 rotation_cw。
void build_display_matrix(std::int32_t matrix[9], DisplayOrientation orientation) {
  // av_display_rotation_set 接受顺时针角度（设置旋转矩阵 R）。
  av_display_rotation_set(matrix, static_cast<double>(orientation.rotation_cw));
  if (orientation.flip_horizontal) {
    // 行向量约定 M = H * R：左乘 H = diag(-1, 1, 1) 把第 0 行取反。
    matrix[0] = -matrix[0];
    matrix[1] = -matrix[1];
  }
}

// 用 FFmpeg 生成带真实 DisplayMatrix 的四象限测试 MP4（编码尺寸 coded_w x coded_h）。
bool write_oriented_mp4(const std::filesystem::path& path, int coded_w, int coded_h,
                        DisplayOrientation orientation, int frame_count = 6) {
  AVFormatContext* fmt_ctx = nullptr;
  const std::string path_str = path.string();
  if (avformat_alloc_output_context2(&fmt_ctx, nullptr, "mp4", path_str.c_str()) < 0 ||
      fmt_ctx == nullptr) {
    return false;
  }

  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_H264);
  if (codec == nullptr) {
    avformat_free_context(fmt_ctx);
    return false;
  }

  AVStream* stream = avformat_new_stream(fmt_ctx, codec);
  AVCodecContext* enc = avcodec_alloc_context3(codec);
  if (stream == nullptr || enc == nullptr) {
    if (enc != nullptr) avcodec_free_context(&enc);
    avformat_free_context(fmt_ctx);
    return false;
  }

  enc->width = coded_w;
  enc->height = coded_h;
  enc->pix_fmt = AV_PIX_FMT_YUV420P;
  enc->time_base = AVRational{1, 30};
  enc->framerate = AVRational{30, 1};
  enc->gop_size = 15;
  enc->max_b_frames = 0;
  enc->color_primaries = AVCOL_PRI_BT709;
  enc->color_trc = AVCOL_TRC_BT709;
  enc->colorspace = AVCOL_SPC_BT709;
  enc->color_range = AVCOL_RANGE_MPEG;
  if ((fmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  }
  av_opt_set(enc->priv_data, "preset", "ultrafast", 0);
  av_opt_set(enc->priv_data, "crf", "16", 0);

  bool ok = (avcodec_open2(enc, codec, nullptr) >= 0) &&
            (avcodec_parameters_from_context(stream->codecpar, enc) >= 0);
  stream->time_base = enc->time_base;

  if (ok && !orientation.is_identity()) {
    auto* matrix = static_cast<std::int32_t*>(av_mallocz(9 * sizeof(std::int32_t)));
    if (matrix == nullptr) {
      ok = false;
    } else {
      build_display_matrix(matrix, orientation);
      if (av_packet_side_data_add(&stream->codecpar->coded_side_data,
                                  &stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX,
                                  matrix, 9 * sizeof(std::int32_t), 0) == nullptr) {
        av_free(matrix);
        ok = false;
      }
    }
  }

  if (ok && avio_open(&fmt_ctx->pb, path_str.c_str(), AVIO_FLAG_WRITE) < 0) {
    ok = false;
  }
  if (ok && avformat_write_header(fmt_ctx, nullptr) < 0) {
    ok = false;
  }

  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  if (ok && (frame == nullptr || pkt == nullptr)) {
    ok = false;
  }
  if (ok) {
    frame->format = enc->pix_fmt;
    frame->width = enc->width;
    frame->height = enc->height;
    ok = (av_frame_get_buffer(frame, 32) >= 0);
  }

  for (int i = 0; ok && i < frame_count; ++i) {
    if (av_frame_make_writable(frame) < 0) {
      ok = false;
      break;
    }
    fill_quadrants_yuv420p(frame);
    frame->pts = i;
    if (avcodec_send_frame(enc, frame) < 0) {
      ok = false;
      break;
    }
    while (avcodec_receive_packet(enc, pkt) == 0) {
      av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
      pkt->stream_index = stream->index;
      if (av_interleaved_write_frame(fmt_ctx, pkt) < 0) {
        ok = false;
        break;
      }
      av_packet_unref(pkt);
    }
  }

  if (ok && avcodec_send_frame(enc, nullptr) >= 0) {
    while (avcodec_receive_packet(enc, pkt) == 0) {
      av_packet_rescale_ts(pkt, enc->time_base, stream->time_base);
      pkt->stream_index = stream->index;
      if (av_interleaved_write_frame(fmt_ctx, pkt) < 0) {
        ok = false;
        break;
      }
      av_packet_unref(pkt);
    }
  }

  if (ok && av_write_trailer(fmt_ctx) < 0) {
    ok = false;
  }

  if (frame != nullptr) av_frame_free(&frame);
  if (pkt != nullptr) av_packet_free(&pkt);
  if (fmt_ctx->pb != nullptr) avio_closep(&fmt_ctx->pb);
  avcodec_free_context(&enc);
  avformat_free_context(fmt_ctx);
  return ok;
}

void expect_bgra_near(const std::uint8_t* bgra, std::uint32_t width, std::uint32_t x,
                      std::uint32_t y, Rgb expected, int tolerance = 35) {
  const std::uint8_t* px = bgra + (static_cast<std::size_t>(y) * width + x) * 4U;
  EXPECT_TRUE(std::abs(static_cast<int>(px[2]) - static_cast<int>(expected.r)) <= tolerance);
  EXPECT_TRUE(std::abs(static_cast<int>(px[1]) - static_cast<int>(expected.g)) <= tolerance);
  EXPECT_TRUE(std::abs(static_cast<int>(px[0]) - static_cast<int>(expected.b)) <= tolerance);
}

void expect_quadrants(const std::uint8_t* bgra, std::uint32_t w, std::uint32_t h,
                      Rgb tl, Rgb tr, Rgb bl, Rgb br, int tolerance = 35) {
  const std::uint32_t lx = w / 4U;
  const std::uint32_t rx = (w * 3U) / 4U;
  const std::uint32_t ty = h / 4U;
  const std::uint32_t by = (h * 3U) / 4U;
  expect_bgra_near(bgra, w, lx, ty, tl, tolerance);
  expect_bgra_near(bgra, w, rx, ty, tr, tolerance);
  expect_bgra_near(bgra, w, lx, by, bl, tolerance);
  expect_bgra_near(bgra, w, rx, by, br, tolerance);
}

}  // namespace

TEST(DisplayOrientation, ParsesAllEightOrthogonalDisplayMatrices) {
  for (int rot : {0, 90, 180, 270}) {
    for (bool flip : {false, true}) {
      std::int32_t matrix[9]{};
      const DisplayOrientation expected{rot, flip};
      build_display_matrix(matrix, expected);
      const DisplayOrientation parsed = parse_display_matrix(matrix);
      EXPECT_EQ(parsed.rotation_cw, expected.rotation_cw);
      EXPECT_EQ(parsed.flip_horizontal, expected.flip_horizontal);
    }
  }
}

TEST(DisplayOrientation, ComputeGeometryAppliesSarBeforeRotation) {
  // 1440x1080 + SAR 4:3 -> 方形 1920x1080 -> 顺时针 90° -> 展示 1080x1920。
  const DisplayGeometry hdv_portrait =
      compute_display_geometry(1440, 1080, 4, 3, DisplayOrientation{90, false});
  EXPECT_EQ(hdv_portrait.display_width, std::uint32_t{1080});
  EXPECT_EQ(hdv_portrait.display_height, std::uint32_t{1920});
  EXPECT_TRUE(hdv_portrait.needs_transform());
  EXPECT_TRUE(std::abs(hdv_portrait.sar_scale_x - (4.0 / 3.0)) < 1e-6);
  EXPECT_TRUE(std::abs(hdv_portrait.sar_scale_y - 1.0) < 1e-6);

  // SAR < 1（3:4）朝不缩小方向拉高：1080x1440 -> 1080x1920 -> 顺时针 90° -> 1920x1080。
  const DisplayGeometry tall_sar =
      compute_display_geometry(1080, 1440, 3, 4, DisplayOrientation{90, false});
  EXPECT_EQ(tall_sar.display_width, std::uint32_t{1920});
  EXPECT_EQ(tall_sar.display_height, std::uint32_t{1080});
  EXPECT_TRUE(std::abs(tall_sar.sar_scale_x - 1.0) < 1e-6);
  EXPECT_TRUE(std::abs(tall_sar.sar_scale_y - (4.0 / 3.0)) < 1e-6);

  // 0° 方形像素：无需插入 TransformStage。
  const DisplayGeometry identity =
      compute_display_geometry(1920, 1080, 1, 1, DisplayOrientation{0, false});
  EXPECT_FALSE(identity.needs_transform());
  EXPECT_EQ(identity.display_width, std::uint32_t{1920});
  EXPECT_EQ(identity.display_height, std::uint32_t{1080});
}

TEST(DisplayOrientation, LegacyRotateMetadataFallbackWorksWithoutSideData) {
  AVFormatContext* fmt_ctx = avformat_alloc_context();
  ASSERT_TRUE(fmt_ctx != nullptr);
  AVStream* stream = avformat_new_stream(fmt_ctx, nullptr);
  ASSERT_TRUE(stream != nullptr);

  av_dict_set(&stream->metadata, "rotate", "90", 0);
  EXPECT_EQ(resolve_stream_orientation(stream).rotation_cw, 90);
  EXPECT_FALSE(resolve_stream_orientation(stream).flip_horizontal);

  av_dict_set(&stream->metadata, "rotate", "180", 0);
  EXPECT_EQ(resolve_stream_orientation(stream).rotation_cw, 180);

  av_dict_set(&stream->metadata, "rotate", "270", 0);
  EXPECT_EQ(resolve_stream_orientation(stream).rotation_cw, 270);

  av_dict_set(&stream->metadata, "rotate", "-90", 0);
  EXPECT_EQ(resolve_stream_orientation(stream).rotation_cw, 270);

  avformat_free_context(fmt_ctx);
}

TEST(DisplayOrientation, SoftImageDecoderAppliesFlipAndRotation) {
  // EXIF 5（主对角线转置）等价于 先水平翻转 + 再顺时针 270°：
  // 源图 [TL=Red, TR=Green; BL=Blue, BR=Yellow]
  // 先水平翻 -> [Green, Red; Yellow, Blue]
  // 再顺时针 270°（逆时针 90°）-> [TL=Red, TR=Blue; BL=Green, BR=Yellow]
  const std::filesystem::path mp4_path = temp_dir() / "still_exif5_transpose.mp4";
  std::error_code ec;
  std::filesystem::remove(mp4_path, ec);
  ASSERT_TRUE(write_oriented_mp4(mp4_path, 64, 32, DisplayOrientation{270, true}, /*frame_count=*/3));

  FFmpegSoftImageDecoder decoder;
  auto decoded = decoder.decode_file(mp4_path.string());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, std::uint32_t{32});
  EXPECT_EQ(decoded.value().height, std::uint32_t{64});
  expect_quadrants(static_cast<const std::uint8_t*>(decoded.value().frame.payload()),
                   decoded.value().width, decoded.value().height,
                   kRed, kBlue, kGreen, kYellow);

  std::filesystem::remove(mp4_path, ec);
}

TEST(DisplayOrientation, VideoPipelineCorrectsRotationAndFlipAcrossProbeGrabberAndExporter) {
  struct Case {
    const char* name;
    DisplayOrientation orientation;
    std::uint32_t expect_w;
    std::uint32_t expect_h;
    Rgb tl;
    Rgb tr;
    Rgb bl;
    Rgb br;
  };
  // 源编码 160x96 四象限：[TL=Red, TR=Green; BL=Blue, BR=Yellow]
  const std::array<Case, 4> cases{{
      // 顺时针 90° -> [TL=Blue, TR=Red; BL=Yellow, BR=Green]
      {"rot90", {90, false}, 96, 160, kBlue, kRed, kYellow, kGreen},
      // 顺时针 180° -> [TL=Yellow, TR=Blue; BL=Green, BR=Red]
      {"rot180", {180, false}, 160, 96, kYellow, kBlue, kGreen, kRed},
      // 顺时针 270° -> [TL=Green, TR=Yellow; BL=Red, BR=Blue]
      {"rot270", {270, false}, 96, 160, kGreen, kYellow, kRed, kBlue},
      // 先水平翻转 -> [Green, Red; Yellow, Blue]；再顺时针 90° -> [TL=Yellow, TR=Green; BL=Blue, BR=Red]
      {"flip_rot90", {90, true}, 96, 160, kYellow, kGreen, kBlue, kRed},
  }};

  std::error_code ec;
  for (const Case& c : cases) {
    const std::filesystem::path in_mp4 = temp_dir() / (std::string("src_") + c.name + ".mp4");
    std::filesystem::remove(in_mp4, ec);
    ASSERT_TRUE(write_oriented_mp4(in_mp4, 160, 96, c.orientation));

    // 1) probe_media 验证元数据与展示尺寸。
    const Expected<MediaProbe> probed = mediaflow::editor::probe_media(in_mp4.string());
    ASSERT_TRUE(probed.has_value());
    ASSERT_TRUE(probed.value().video.has_value());
    EXPECT_EQ(probed.value().video->rotation_cw, c.orientation.rotation_cw);
    EXPECT_EQ(probed.value().video->flip_horizontal, c.orientation.flip_horizontal);
    EXPECT_EQ(probed.value().width, c.expect_w);
    EXPECT_EQ(probed.value().height, c.expect_h);

    // 2) Grabber 验证 VideoPipeline 抽帧结果已按展示尺寸与四象限方向旋正。
    TestOpener opener;
    auto created = MediaFlowEditor::create(EditorConfig{in_mp4.parent_path().string(), &opener});
    ASSERT_TRUE(created.has_value());
    MediaFlowEditor& editor = *created.value();
    ASSERT_TRUE(editor.load(make_video_draft(in_mp4.filename().string(), c.expect_w, c.expect_h, 180))
                    .ok());
    ASSERT_TRUE(editor.attach_grabber(GrabberConfig{}).ok());
    const Expected<GrabbedFrame> grabbed =
        editor.grabber().grab(std::chrono::milliseconds(50), GrabOptions{});
    ASSERT_TRUE(grabbed.has_value());
    EXPECT_EQ(grabbed.value().width, c.expect_w);
    EXPECT_EQ(grabbed.value().height, c.expect_h);
    expect_quadrants(grabbed.value().pixels.data(), grabbed.value().width, grabbed.value().height,
                     c.tl, c.tr, c.bl, c.br);

    // 3) 对 90° 竖拍验证 Exporter 导出成片：rotation_cw 必须归零且像素无二次旋转。
    if (c.orientation.rotation_cw == 90 && !c.orientation.flip_horizontal) {
      const std::filesystem::path out_mp4 = temp_dir() / "exported_rot90.mp4";
      std::filesystem::remove(out_mp4, ec);

      ExportConfig exp_cfg;
      exp_cfg.output_path = out_mp4.string();
      exp_cfg.video.fps = RationalFps{30, 1};
      exp_cfg.video.speed_preset = mediaflow::hal::EncoderSpeedPreset::fast;
      ASSERT_TRUE(editor.retarget_to_exporter(exp_cfg).ok());
      ASSERT_TRUE(editor.exporter().start().ok());
      ASSERT_TRUE(editor.exporter().wait().ok());

      const Expected<MediaProbe> exp_probe = mediaflow::editor::probe_media(out_mp4.string());
      ASSERT_TRUE(exp_probe.has_value());
      ASSERT_TRUE(exp_probe.value().video.has_value());
      EXPECT_EQ(exp_probe.value().video->rotation_cw, 0);
      EXPECT_FALSE(exp_probe.value().video->flip_horizontal);
      EXPECT_EQ(exp_probe.value().width, c.expect_w);
      EXPECT_EQ(exp_probe.value().height, c.expect_h);

      // 重新抽帧确认导出成片四象限方向无二次旋转。
      auto verify_ed = MediaFlowEditor::create(EditorConfig{out_mp4.parent_path().string(), &opener});
      ASSERT_TRUE(verify_ed.has_value());
      ASSERT_TRUE(verify_ed.value()
                      ->load(make_video_draft(out_mp4.filename().string(), c.expect_w, c.expect_h, 150))
                      .ok());
      ASSERT_TRUE(verify_ed.value()->attach_grabber(GrabberConfig{}).ok());
      const Expected<GrabbedFrame> exp_frame =
          verify_ed.value()->grabber().grab(std::chrono::milliseconds(50), GrabOptions{});
      ASSERT_TRUE(exp_frame.has_value());
      expect_quadrants(exp_frame.value().pixels.data(), exp_frame.value().width,
                       exp_frame.value().height, c.tl, c.tr, c.bl, c.br);
      ASSERT_TRUE(verify_ed.value()->release_resources().ok());
      std::filesystem::remove(out_mp4, ec);
    }

    ASSERT_TRUE(editor.release_resources().ok());
    std::filesystem::remove(in_mp4, ec);
  }
}
