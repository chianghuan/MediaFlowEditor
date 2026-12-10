// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_image_decoder.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/exporter.hpp"
#include "mediaflow/pipeline/image_source_stage.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BackendKind;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::InlineExecutor;
using mediaflow::core::SourceId;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::VideoResult;
using mediaflow::core::VideoToken;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::ExportConfig;
using mediaflow::editor::ExportSnapshot;
using mediaflow::editor::ExportState;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::ffmpeg::FFmpegSoftImageDecoder;
using mediaflow::hal::DecodedImage;
using mediaflow::hal::IImageDecoder;
using mediaflow::hal::ImageDecodeOptions;
using mediaflow::hal::PixelFormat;
using mediaflow::pipeline::ImageSourceStage;
using mediaflow::platform::common::DesktopCpuRenderer;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const char* name) {
    path = std::filesystem::temp_directory_path() /
           (std::string("mediaflow_img_test_") + name + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 写入标准 32-bit BGRA BMP（无压缩，带 Alpha 通道）。
bool write_bgra_bmp(const std::filesystem::path& file_path, std::uint32_t width,
                    std::uint32_t height, const std::vector<std::uint8_t>& bgra) {
  if (bgra.size() != static_cast<std::size_t>(width) * height * 4U) {
    return false;
  }
  const std::uint32_t pixel_bytes = width * height * 4U;
  const std::uint32_t file_size = 54U + pixel_bytes;

  std::uint8_t header[54]{};
  header[0] = 'B';
  header[1] = 'M';
  std::memcpy(header + 2, &file_size, 4);
  const std::uint32_t offset = 54U;
  std::memcpy(header + 10, &offset, 4);
  const std::uint32_t dib_size = 40U;
  std::memcpy(header + 14, &dib_size, 4);
  const auto w_i32 = static_cast<std::int32_t>(width);
  // 负高度表示自顶向下扫描行。
  const auto h_i32 = -static_cast<std::int32_t>(height);
  std::memcpy(header + 18, &w_i32, 4);
  std::memcpy(header + 22, &h_i32, 4);
  const std::uint16_t planes = 1;
  const std::uint16_t bpp = 32;
  std::memcpy(header + 26, &planes, 2);
  std::memcpy(header + 28, &bpp, 2);
  std::memcpy(header + 34, &pixel_bytes, 4);

  std::ofstream out(file_path, std::ios::binary);
  if (!out) {
    return false;
  }
  out.write(reinterpret_cast<const char*>(header), sizeof(header));
  out.write(reinterpret_cast<const char*>(bgra.data()),
            static_cast<std::streamsize>(bgra.size()));
  return out.good();
}

// 用 FFmpeg PNG 编码器生成真实带 Alpha 通道的 RGBA PNG 文件。
bool write_rgba_png(const std::filesystem::path& file_path, int width, int height,
                    const std::vector<std::uint8_t>& rgba) {
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
  if (codec == nullptr) {
    return false;
  }
  AVCodecContext* ctx = avcodec_alloc_context3(codec);
  if (ctx == nullptr) {
    return false;
  }
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = AV_PIX_FMT_RGBA;
  ctx->time_base = AVRational{1, 25};
  if (avcodec_open2(ctx, codec, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }
  AVFrame* frame = av_frame_alloc();
  frame->format = AV_PIX_FMT_RGBA;
  frame->width = width;
  frame->height = height;
  if (av_frame_get_buffer(frame, 0) < 0) {
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return false;
  }
  for (int y = 0; y < height; ++y) {
    std::memcpy(frame->data[0] + y * frame->linesize[0],
                rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4U,
                static_cast<std::size_t>(width) * 4U);
  }
  AVPacket* pkt = av_packet_alloc();
  bool ok = false;
  if (avcodec_send_frame(ctx, frame) >= 0 && avcodec_receive_packet(ctx, pkt) == 0) {
    std::ofstream out(file_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(pkt->data), pkt->size);
    ok = out.good();
  }
  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return ok;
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

class CountingStubImageDecoder final : public IImageDecoder {
 public:
  explicit CountingStubImageDecoder(bool succeed, int* calls)
      : succeed_(succeed), calls_(calls), pool_(mediaflow::core::byte_buffer_traits(16), 0) {}

  std::string_view name() const noexcept override { return "stub_native_image"; }

  Expected<DecodedImage> decode_file(std::string_view /*path*/,
                                     const ImageDecodeOptions& /*options*/) override {
    if (calls_ != nullptr) {
      ++(*calls_);
    }
    if (!succeed_) {
      return ErrorCode::unsupported_format;
    }
    auto handle = pool_.acquire();
    std::memset(handle.data(), 0x7F, 16);
    DecodedImage img;
    img.frame = mediaflow::core::FrameRef(std::move(handle));
    img.width = 2;
    img.height = 2;
    img.stride = 8;
    img.format = PixelFormat::bgra8;
    return img;
  }

 private:
  bool succeed_ = false;
  int* calls_ = nullptr;
  mediaflow::core::FrameBufferPool pool_;
};

}  // namespace

TEST(SoftImageDecoder, DecodesRgbaPngPreservingAlphaChannel) {
  TempDir dir("png_alpha");
  const std::filesystem::path png_path = dir.path / "sticker.png";
  // 2x2 RGBA: 红(不透明), 绿(半透明 a=128), 蓝(全透明 a=0), 白(不透明)
  const std::vector<std::uint8_t> rgba{
      255, 0,   0,   255,  // (0,0) R
      0,   255, 0,   128,  // (1,0) G, a=128
      0,   0,   255, 0,    // (0,1) B, a=0
      255, 255, 255, 255,  // (1,1) W
  };
  ASSERT_TRUE(write_rgba_png(png_path, 2, 2, rgba));

  FFmpegSoftImageDecoder decoder;
  const Expected<DecodedImage> decoded = decoder.decode_file(png_path.string());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 2U);
  EXPECT_EQ(decoded.value().height, 2U);
  EXPECT_EQ(decoded.value().stride, 8U);
  EXPECT_EQ(decoded.value().format, PixelFormat::bgra8);
  ASSERT_TRUE(decoded.value().frame.valid());

  const auto* px = decoded.value().frame.as<std::uint8_t>();
  // BGRA8: (0,0) = (0, 0, 255, 255)
  EXPECT_EQ(px[0], 0U);
  EXPECT_EQ(px[1], 0U);
  EXPECT_EQ(px[2], 255U);
  EXPECT_EQ(px[3], 255U);
  // (1,0) = (0, 255, 0, 128)
  EXPECT_EQ(px[4], 0U);
  EXPECT_EQ(px[5], 255U);
  EXPECT_EQ(px[6], 0U);
  EXPECT_EQ(px[7], 128U);
  // (0,1) = (255, 0, 0, 0)
  EXPECT_EQ(px[8], 255U);
  EXPECT_EQ(px[9], 0U);
  EXPECT_EQ(px[10], 0U);
  EXPECT_EQ(px[11], 0U);
}

TEST(SoftImageDecoder, DownsamplesOversizedImagePreservingAspectRatio) {
  TempDir dir("downsample");
  const std::filesystem::path bmp_path = dir.path / "wide.bmp";
  // 8x4 纯色 BGRA BMP
  std::vector<std::uint8_t> bgra(8U * 4U * 4U, 0);
  for (std::size_t i = 0; i < 8U * 4U; ++i) {
    bgra[i * 4 + 0] = 40;
    bgra[i * 4 + 1] = 120;
    bgra[i * 4 + 2] = 200;
    bgra[i * 4 + 3] = 255;
  }
  ASSERT_TRUE(write_bgra_bmp(bmp_path, 8, 4, bgra));

  FFmpegSoftImageDecoder decoder;
  ImageDecodeOptions opts;
  opts.max_width = 4;
  opts.max_height = 4;
  const Expected<DecodedImage> decoded = decoder.decode_file(bmp_path.string(), opts);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 4U);
  EXPECT_EQ(decoded.value().height, 2U);
  const auto* px = decoded.value().frame.as<std::uint8_t>();
  EXPECT_EQ(px[0], 40U);
  EXPECT_EQ(px[1], 120U);
  EXPECT_EQ(px[2], 200U);
  EXPECT_EQ(px[3], 255U);
}

TEST(SoftImageDecoder, InvalidAndMissingPathsReturnErrors) {
  FFmpegSoftImageDecoder decoder;
  EXPECT_EQ(decoder.decode_file("").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.decode_file("nonexistent_image_99999.png").error(),
            ErrorCode::container_open_failed);
}

TEST(ImageSourceStage, PrefersPlatformBackendAndFallsBackToFfmpegWithCaching) {
  TempDir dir("stage_cache");
  const std::filesystem::path bmp_path = dir.path / "card.bmp";
  const std::vector<std::uint8_t> bgra(4U * 4U * 4U, 200U);
  ASSERT_TRUE(write_bgra_bmp(bmp_path, 4, 4, bgra));

  InlineExecutor exec;
  DesktopCpuRenderer renderer;
  int stub_calls = 0;
  std::vector<std::unique_ptr<IImageDecoder>> decoders;
  // 首位原生桩返回 unsupported_format，验证自动回落到第二位 FFmpeg 软解，且只解码一次。
  decoders.push_back(std::make_unique<CountingStubImageDecoder>(false, &stub_calls));
  decoders.push_back(std::make_unique<FFmpegSoftImageDecoder>());

  std::unordered_map<SourceId, std::string> paths{{SourceId{7}, bmp_path.string()}};
  ImageSourceStage stage("track.1.image", exec, renderer.context(), std::move(decoders),
                         std::move(paths));

  VideoToken token;
  token.context.epoch = 1;
  token.context.id = 1;
  mediaflow::core::ClipRequest req;
  req.clip_id = 1;
  req.track = 1;
  req.source = 7;
  token.clips.push_back(req);

  const VideoResult r1 = mediaflow::core::sync_wait(stage.execute(token));
  ASSERT_EQ(r1.status, StageStatus::ok);
  ASSERT_TRUE(r1.frame.valid());
  EXPECT_EQ(stub_calls, 1);
  EXPECT_EQ(stage.cached_count(), std::size_t{1});

  // 第二拍直接命中缓存，不再调用任何解码器。
  token.context.id = 2;
  const VideoResult r2 = mediaflow::core::sync_wait(stage.execute(token));
  ASSERT_EQ(r2.status, StageStatus::ok);
  ASSERT_TRUE(r2.frame.valid());
  EXPECT_EQ(stub_calls, 1);
}

TEST(ImageSourceStage, EndToEndImageDraftExportsToMp4) {
  TempDir dir("e2e_export");
  const std::filesystem::path png_path = dir.path / "cover.png";
  std::vector<std::uint8_t> rgba(64U * 64U * 4U, 0);
  for (std::size_t i = 0; i < 64U * 64U; ++i) {
    rgba[i * 4 + 0] = 220;
    rgba[i * 4 + 1] = 80;
    rgba[i * 4 + 2] = 40;
    rgba[i * 4 + 3] = 255;
  }
  ASSERT_TRUE(write_rgba_png(png_path, 64, 64, rgba));

  const std::string draft_json = R"json({
    "version": 1,
    "canvas": {"width": 160, "height": 120},
    "assets": [
      {"id": "img1", "path": "cover.png"}
    ],
    "tracks": [
      {
        "id": "v-img",
        "kind": "video",
        "clips": [
          {
            "type": "image",
            "asset": "img1",
            "layer": 0,
            "timeline": {"start": 0, "end": 500},
            "attachments": [
              {"type": "transform", "scale": {"x": 1.0, "y": 1.0}, "translate": {"x": 0.1, "y": 0.1}}
            ]
          }
        ]
      }
    ]
  })json";

  FileAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{dir.path.string(), &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();

  ASSERT_TRUE(editor.load(draft_json).ok());
  EXPECT_EQ(editor.warnings().size(), std::size_t{0});
  EXPECT_EQ(editor.duration(), std::chrono::milliseconds(500));

  const std::filesystem::path out_mp4 = dir.path / "image_out.mp4";
  ExportConfig cfg{};
  cfg.output_path = out_mp4.string();
  cfg.video.fps = mediaflow::core::RationalFps{10, 1};
  cfg.audio.enabled = false;
  ASSERT_TRUE(editor.attach_exporter(cfg).ok());

  double last_progress = 0.0;
  ASSERT_TRUE(editor.exporter()
                  .start([&](const ExportSnapshot& snap) { last_progress = snap.progress; })
                  .ok());
  ASSERT_TRUE(editor.exporter().wait().ok());

  const ExportSnapshot snap = editor.exporter().snapshot();
  EXPECT_EQ(snap.state, ExportState::completed);
  EXPECT_EQ(snap.progress, 1.0);
  EXPECT_EQ(last_progress, 1.0);
  EXPECT_TRUE(snap.committed_frames >= 5U);
  EXPECT_TRUE(std::filesystem::exists(out_mp4));
  EXPECT_TRUE(std::filesystem::file_size(out_mp4) > 0U);
}
