// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/media_extract.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/platform/atomic_file.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/ffmpeg/audio_encoder.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"
#include "mediaflow/ffmpeg/soft_image_encoder.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/pipeline/simd/pixel_kernels.hpp"

namespace mediaflow::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::SourceId;
using core::Status;

std::string escape_json(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char ch : text) {
    if (ch == '\\' || ch == '"') {
      out.push_back('\\');
    }
    out.push_back(ch);
  }
  return out;
}

Status atomic_replace_path(const std::filesystem::path& staged,
                           const std::filesystem::path& target) {
  const Status replaced = core::atomic_replace_file(staged, target);
  if (!replaced.ok()) {
    std::error_code ec;
    std::filesystem::remove(staged, ec);
  }
  return replaced;
}

std::string format_extension(hal::ImageEncodeFormat fmt) {
  switch (fmt) {
    case hal::ImageEncodeFormat::png:
      return ".png";
    case hal::ImageEncodeFormat::jpeg:
      return ".jpg";
    case hal::ImageEncodeFormat::bmp:
      return ".bmp";
    case hal::ImageEncodeFormat::yuv420p:
      return ".yuv";
  }
  return ".png";
}

std::uint8_t clamp_u8(int v) noexcept {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<std::uint8_t>(v);
}

bool decoded_frame_to_bgra(const hal::DecodedFrame& decoded, std::vector<std::uint8_t>& bgra) {
  if (!decoded.frame.valid() || decoded.width == 0 || decoded.height == 0) {
    return false;
  }
  const std::uint32_t w = decoded.width;
  const std::uint32_t h = decoded.height;
  bgra.resize(static_cast<std::size_t>(w) * h * 4U);
  const auto* src = decoded.frame.as<std::uint8_t>();

  if (decoded.pixel_format == hal::DecodedPixelFormat::yuv420p ||
      decoded.pixel_format == hal::DecodedPixelFormat::nv12) {
    const std::size_t y_size = static_cast<std::size_t>(w) * h;
    const std::size_t uv_w = (w + 1U) / 2U;
    const std::size_t uv_h = (h + 1U) / 2U;
    const std::size_t uv_size = uv_w * uv_h;

    pipeline::simd::YuvToRgbParams params;
    params.y_plane = src;
    params.y_stride = w;
    params.u_plane = src + y_size;
    if (decoded.pixel_format == hal::DecodedPixelFormat::nv12) {
      params.nv12 = true;
      params.u_stride = uv_w * 2U;
      params.v_plane = nullptr;
      params.v_stride = 0;
    } else {
      params.nv12 = false;
      params.u_stride = uv_w;
      params.v_plane = src + y_size + uv_size;
      params.v_stride = uv_w;
    }
    params.dst = bgra.data();
    params.dst_stride = static_cast<std::size_t>(w) * 4U;
    params.width = w;
    params.height = h;
    params.dst_bgra = true;
    pipeline::simd::yuv420_to_rgb32(params);
    return true;
  }

  if (decoded.pixel_format == hal::DecodedPixelFormat::yuv422p ||
      decoded.pixel_format == hal::DecodedPixelFormat::yuv444p) {
    const int shift_x = (decoded.pixel_format == hal::DecodedPixelFormat::yuv422p) ? 1 : 0;
    const std::size_t y_size = static_cast<std::size_t>(w) * h;
    const std::size_t uv_w = (w + (shift_x ? 1U : 0U)) >> shift_x;
    const std::size_t uv_size = uv_w * h;
    const std::uint8_t* y_plane = src;
    const std::uint8_t* u_plane = src + y_size;
    const std::uint8_t* v_plane = src + y_size + uv_size;

    for (std::uint32_t y = 0; y < h; ++y) {
      const std::uint8_t* yr = y_plane + static_cast<std::size_t>(y) * w;
      const std::uint8_t* ur = u_plane + static_cast<std::size_t>(y) * uv_w;
      const std::uint8_t* vr = v_plane + static_cast<std::size_t>(y) * uv_w;
      std::uint8_t* dst = bgra.data() + static_cast<std::size_t>(y) * w * 4U;
      for (std::uint32_t x = 0; x < w; ++x) {
        const std::size_t cx = x >> shift_x;
        const double yv = (static_cast<double>(yr[x]) - 16.0) * (255.0 / 219.0);
        const double uv = (static_cast<double>(ur[cx]) - 128.0) * (255.0 / 224.0);
        const double vv = (static_cast<double>(vr[cx]) - 128.0) * (255.0 / 224.0);
        dst[x * 4 + 0] = clamp_u8(static_cast<int>(std::lround(yv + 1.8556 * uv)));
        dst[x * 4 + 1] = clamp_u8(static_cast<int>(std::lround(yv - 0.1873 * uv - 0.4681 * vv)));
        dst[x * 4 + 2] = clamp_u8(static_cast<int>(std::lround(yv + 1.5748 * vv)));
        dst[x * 4 + 3] = 255U;
      }
    }
    return true;
  }

  return false;
}

void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         FillMode fill_mode) noexcept {
  const PresentMapping m = compute_present_mapping(src_w, src_h, dst_w, dst_h, fill_mode);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  if (m.dst.x > 0 || m.dst.y > 0 || m.dst.width < dst_w || m.dst.height < dst_h) {
    std::fill_n(dst_u32, static_cast<std::size_t>(dst_w) * dst_h, 0xFF000000U);
  }
  if (m.src.width == 0 || m.src.height == 0 || m.dst.width == 0 || m.dst.height == 0) {
    return;
  }
  const double scale_x = static_cast<double>(m.src.width) / static_cast<double>(m.dst.width);
  const double scale_y = static_cast<double>(m.src.height) / static_cast<double>(m.dst.height);
  for (std::uint32_t dy = 0; dy < m.dst.height; ++dy) {
    const double sy =
        std::clamp(static_cast<double>(m.src.y) + (static_cast<double>(dy) + 0.5) * scale_y - 0.5,
                   0.0, static_cast<double>(src_h - 1U));
    const auto y0 = static_cast<std::uint32_t>(std::floor(sy));
    const std::uint32_t y1 = std::min(y0 + 1U, src_h - 1U);
    const double fy = sy - static_cast<double>(y0);
    const std::uint8_t* row0 = src + static_cast<std::size_t>(y0) * src_w * 4U;
    const std::uint8_t* row1 = src + static_cast<std::size_t>(y1) * src_w * 4U;
    std::uint8_t* out_row =
        dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4U;
    for (std::uint32_t dx = 0; dx < m.dst.width; ++dx) {
      const double sx =
          std::clamp(static_cast<double>(m.src.x) + (static_cast<double>(dx) + 0.5) * scale_x - 0.5,
                     0.0, static_cast<double>(src_w - 1U));
      const auto x0 = static_cast<std::uint32_t>(std::floor(sx));
      const std::uint32_t x1 = std::min(x0 + 1U, src_w - 1U);
      const double fx = sx - static_cast<double>(x0);
      const std::uint8_t* p00 = row0 + x0 * 4U;
      const std::uint8_t* p10 = row0 + x1 * 4U;
      const std::uint8_t* p01 = row1 + x0 * 4U;
      const std::uint8_t* p11 = row1 + x1 * 4U;
      const double w00 = (1.0 - fx) * (1.0 - fy);
      const double w10 = fx * (1.0 - fy);
      const double w01 = (1.0 - fx) * fy;
      const double w11 = fx * fy;
      std::uint8_t* out_px = out_row + dx * 4U;
      for (int c = 0; c < 4; ++c) {
        const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        out_px[c] = clamp_u8(static_cast<int>(std::lround(val)));
      }
    }
  }
}

const std::array<std::uint8_t, 7>* glyph_5x7(char ch) noexcept {
  static constexpr std::array<std::array<std::uint8_t, 7>, 12> kGlyphs = {{
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
      {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
      {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},
      {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
      {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
      {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
      {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
      {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},
      {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},
  }};
  if (ch >= '0' && ch <= '9') return &kGlyphs[static_cast<std::size_t>(ch - '0')];
  if (ch == ':') return &kGlyphs[10];
  if (ch == '.') return &kGlyphs[11];
  return nullptr;
}

std::string format_short_timecode(std::chrono::nanoseconds ts) {
  const auto total_ms = std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::milliseconds>(ts).count());
  const std::int64_t minutes = total_ms / 60'000;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t tenths = (total_ms % 1'000) / 100;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02lld:%02lld.%lld", static_cast<long long>(minutes),
                static_cast<long long>(seconds), static_cast<long long>(tenths));
  return std::string(buf);
}

void draw_timecode_badge(std::uint8_t* canvas, std::uint32_t canvas_w, std::uint32_t canvas_h,
                         std::uint32_t origin_x, std::uint32_t origin_y, std::uint32_t max_w,
                         std::uint32_t max_h, std::string_view text) noexcept {
  constexpr std::uint32_t kScale = 2U;
  constexpr std::uint32_t kCharW = 6U * kScale;
  constexpr std::uint32_t kCharH = 7U * kScale;
  constexpr std::uint32_t kPad = 4U;

  const std::uint32_t box_w =
      std::min(max_w, static_cast<std::uint32_t>(text.size()) * kCharW + kPad * 2U);
  const std::uint32_t box_h = std::min(max_h, kCharH + kPad * 2U);
  for (std::uint32_t y = 0; y < box_h && origin_y + y < canvas_h; ++y) {
    std::uint8_t* row =
        canvas + (static_cast<std::size_t>(origin_y + y) * canvas_w + origin_x) * 4U;
    for (std::uint32_t x = 0; x < box_w && origin_x + x < canvas_w; ++x) {
      std::uint8_t* px = row + x * 4U;
      px[0] = static_cast<std::uint8_t>((px[0] * 80U) / 255U);
      px[1] = static_cast<std::uint8_t>((px[1] * 80U) / 255U);
      px[2] = static_cast<std::uint8_t>((px[2] * 80U) / 255U);
      px[3] = 255U;
    }
  }
  for (std::size_t idx = 0; idx < text.size(); ++idx) {
    const auto* bits = glyph_5x7(text[idx]);
    if (bits == nullptr) continue;
    const std::uint32_t gx = origin_x + kPad + static_cast<std::uint32_t>(idx) * kCharW;
    const std::uint32_t gy = origin_y + kPad;
    for (std::uint32_t r = 0; r < 7U; ++r) {
      const std::uint8_t row_bits = (*bits)[r];
      for (std::uint32_t c = 0; c < 5U; ++c) {
        if ((row_bits & (1U << (4U - c))) == 0U) continue;
        for (std::uint32_t sy = 0; sy < kScale; ++sy) {
          const std::uint32_t py = gy + r * kScale + sy;
          if (py >= canvas_h || py >= origin_y + box_h) continue;
          for (std::uint32_t sx = 0; sx < kScale; ++sx) {
            const std::uint32_t px_x = gx + c * kScale + sx;
            if (px_x >= canvas_w || px_x >= origin_x + box_w) continue;
            std::uint8_t* px = canvas + (static_cast<std::size_t>(py) * canvas_w + px_x) * 4U;
            px[0] = 255U;
            px[1] = 255U;
            px[2] = 255U;
            px[3] = 255U;
          }
        }
      }
    }
  }
}

// 单素材关键帧解码会话：仅订阅视频流、单线程软解、1 个关键帧包直接出 1 帧（零 P/B 帧解码开销）。
class KeyframeReaderSession {
 public:
  Status open(std::string_view media_path) {
    ffmpeg::ReaderOptions r_opts;
    r_opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::video);
    reader_ = std::make_unique<ffmpeg::MultiStreamReader>(r_opts);
    Expected<ffmpeg::ContainerInfo> opened = reader_->open(std::string(media_path));
    if (!opened) {
      return opened.error();
    }
    const ffmpeg::ContainerInfo& info = opened.value();
    if (!info.video_stream_index.has_value()) {
      return ErrorCode::unsupported_format;
    }
    const ffmpeg::StreamInfo* vs = nullptr;
    for (const ffmpeg::StreamInfo& s : info.streams) {
      if (s.kind == hal::StreamKind::video && s.stream_index == info.video_stream_index.value()) {
        vs = &s;
        break;
      }
    }
    if (vs == nullptr || vs->video.width == 0 || vs->video.height == 0) {
      return ErrorCode::unsupported_format;
    }

    duration_ = info.duration;
    width_ = vs->video.width;
    height_ = vs->video.height;

    ffmpeg::SoftDecoderOptions dec_opts;
    dec_opts.thread_count = 1;  // 单线程关键帧直出，无帧级并行缓冲延迟。
    decoder_ = std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(dec_opts);
    hal::DecoderConfig dec_cfg;
    dec_cfg.width = vs->video.width;
    dec_cfg.height = vs->video.height;
    dec_cfg.selected_capabilities.codec = vs->video.codec_name;
    dec_cfg.parameter_sets = vs->video.parameter_sets;
    return decoder_->configure(dec_cfg);
  }

  Expected<GrabbedFrame> decode_single_keyframe_packet(const ffmpeg::EncodedPacket& pkt,
                                                       const GrabOptions& grab_opts) {
    static_cast<void>(decoder_->flush());
    if (const Status sub = decoder_->submit_packet(pkt); !sub.ok()) {
      return sub.error();
    }
    core::VideoToken tok;
    Expected<hal::DecodedFrame> decoded = core::sync_wait(decoder_->retrieve(tok));
    if (!decoded && decoded.error() == ErrorCode::not_ready) {
      static_cast<void>(decoder_->signal_end_of_stream());
      decoded = core::sync_wait(decoder_->retrieve(tok));
    }
    static_cast<void>(decoder_->flush());
    if (!decoded) {
      return decoded.error();
    }

    std::vector<std::uint8_t> raw_bgra;
    if (!decoded_frame_to_bgra(decoded.value(), raw_bgra)) {
      return ErrorCode::unsupported_format;
    }
    const GrabSize out_size = resolve_grab_size(grab_opts.width, grab_opts.height,
                                                decoded.value().width, decoded.value().height,
                                                grab_opts.align_even);
    if (out_size.width == 0 || out_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    GrabbedFrame out;
    out.width = out_size.width;
    out.height = out_size.height;
    out.stride = out_size.width * 4U;
    out.format = hal::PixelFormat::bgra8;
    out.pts = decoded.value().pts;
    if (out_size.width == decoded.value().width && out_size.height == decoded.value().height) {
      out.pixels = std::move(raw_bgra);
    } else {
      out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);
      resample_bgra_frame(raw_bgra.data(), decoded.value().width, decoded.value().height,
                          out.pixels.data(), out_size.width, out_size.height, grab_opts.fill_mode);
    }
    return out;
  }

  // 直接 seek 到目标前的最近关键帧，只解码该 1 个 I 帧（跳过所有 P/B 帧）。
  Expected<GrabbedFrame> grab_nearest_keyframe(std::chrono::nanoseconds target_ts,
                                               const GrabOptions& grab_opts) {
    if (const Status sought = reader_->seek(target_ts); !sought.ok()) {
      return sought.error();
    }
    for (std::size_t scanned = 0; scanned < 4096; ++scanned) {
      Expected<ffmpeg::EncodedPacket> pkt =
          core::sync_wait(reader_->next_packet(hal::StreamKind::video));
      if (!pkt) {
        return pkt.error();
      }
      if (!pkt.value().is_key_frame) {
        continue;
      }
      return decode_single_keyframe_packet(pkt.value(), grab_opts);
    }
    return ErrorCode::decode_failed;
  }

  ffmpeg::MultiStreamReader& reader() noexcept { return *reader_; }
  std::chrono::nanoseconds duration() const noexcept { return duration_; }
  std::uint32_t width() const noexcept { return width_; }
  std::uint32_t height() const noexcept { return height_; }

 private:
  std::unique_ptr<ffmpeg::MultiStreamReader> reader_;
  std::unique_ptr<ffmpeg::FFmpegSoftVideoDecoder> decoder_;
  std::chrono::nanoseconds duration_{0};
  std::uint32_t width_ = 0;
  std::uint32_t height_ = 0;
};

Status save_grabbed_frame(const GrabbedFrame& frame, std::string_view output_path,
                          const GrabSaveOptions& options) {
  ffmpeg::FFmpegSoftImageEncoder encoder;
  hal::ImageInput input;
  input.data = frame.pixels.data();
  input.width = frame.width;
  input.height = frame.height;
  input.stride = frame.stride;
  input.format = frame.format;

  hal::ImageEncodeOptions enc_opts;
  enc_opts.format = options.format;
  enc_opts.jpeg_quality = options.jpeg_quality;
  enc_opts.color = options.color;
  return encoder.encode_to_file(input, output_path, enc_opts);
}

class SingleFileOpener final : public draft::AssetOpener {
 public:
  Expected<SourceId> open(std::string_view /*asset_id*/, std::string_view resolved_path) override {
    if (!std::filesystem::exists(core::utf8_to_path(resolved_path))) {
      return ErrorCode::container_open_failed;
    }
    return SourceId{1};
  }
};

struct GrabSession {
  SingleFileOpener opener;
  std::unique_ptr<MediaFlowEditor> editor;
};

Expected<std::unique_ptr<GrabSession>> open_single_asset_grabber(std::string_view media_path) {
  if (media_path.empty()) {
    return ErrorCode::invalid_argument;
  }
  const Expected<MediaProbe> probed = probe_media(media_path);
  if (!probed) {
    return probed.error();
  }
  const MediaProbe& info = probed.value();
  if (!info.has_video() || info.width == 0 || info.height == 0) {
    return ErrorCode::unsupported_format;
  }

  const std::filesystem::path abs_path = std::filesystem::absolute(core::utf8_to_path(media_path));
  const std::string root = core::path_to_utf8(abs_path.parent_path());
  const std::string filename = escape_json(core::path_to_utf8(abs_path.filename()));

  const std::int64_t end_ms =
      info.kind == MediaKind::image
          ? 1000
          : std::max<std::int64_t>(
                100, std::chrono::duration_cast<std::chrono::milliseconds>(info.duration).count());

  std::string draft_json;
  if (info.kind == MediaKind::image) {
    draft_json = R"json({"version":1,"canvas":{"width":)json" + std::to_string(info.width) +
                 R"json(,"height":)json" + std::to_string(info.height) +
                 R"json(},"assets":[{"id":"a","path":")json" + filename +
                 R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"image","asset":"a","timeline":{"start":0,"end":)json" +
                 std::to_string(end_ms) + R"json(}}]}]})json";
  } else {
    draft_json = R"json({"version":1,"canvas":{"width":)json" + std::to_string(info.width) +
                 R"json(,"height":)json" + std::to_string(info.height) +
                 R"json(},"assets":[{"id":"a","path":")json" + filename +
                 R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"video","asset":"a","volume":0,"timeline":{"start":0,"end":)json" +
                 std::to_string(end_ms) + R"json(},"source":{"in":0,"out":)json" +
                 std::to_string(end_ms) + R"json(}}]}]})json";
  }

  auto session = std::make_unique<GrabSession>();
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{root, &session->opener});
  if (!created) {
    return created.error();
  }
  session->editor = std::move(created.value());
  if (const Status loaded = session->editor->load(draft_json); !loaded.ok()) {
    return loaded.error();
  }
  if (const Status attached = session->editor->attach_grabber(); !attached.ok()) {
    return attached.error();
  }
  return session;
}

}  // namespace

Status extract_audio(std::string_view media_path, std::string_view output_path,
                     const ExtractAudioOptions& options) {
  if (media_path.empty() || output_path.empty() ||
      options.start < std::chrono::nanoseconds::zero()) {
    return ErrorCode::invalid_argument;
  }
  if (options.end > std::chrono::nanoseconds::zero() && options.end <= options.start) {
    return ErrorCode::invalid_argument;
  }

  ffmpeg::ReaderOptions reader_opts;
  reader_opts.subscribed_kinds = 1U << static_cast<unsigned>(hal::StreamKind::audio);
  ffmpeg::MultiStreamReader reader(reader_opts);
  Expected<ffmpeg::ContainerInfo> opened = reader.open(std::string(media_path));
  if (!opened) {
    return opened.error();
  }

  const ffmpeg::ContainerInfo& container = opened.value();
  if (!container.audio_stream_index.has_value()) {
    return ErrorCode::unsupported_format;
  }
  const ffmpeg::StreamInfo* audio_stream = nullptr;
  for (const ffmpeg::StreamInfo& s : container.streams) {
    if (s.kind == hal::StreamKind::audio &&
        s.stream_index == container.audio_stream_index.value()) {
      audio_stream = &s;
      break;
    }
  }
  if (audio_stream == nullptr || audio_stream->audio.sample_rate == 0 ||
      audio_stream->audio.channel_count == 0) {
    return ErrorCode::unsupported_format;
  }

  ffmpeg::FFmpegSoftAudioDecoder decoder;
  ffmpeg::SoftAudioDecoderConfig dec_cfg;
  dec_cfg.codec = audio_stream->audio.codec_name;
  dec_cfg.parameter_sets = audio_stream->audio.parameter_sets;
  if (const Status cfg_st = decoder.configure(dec_cfg); !cfg_st.ok()) {
    return cfg_st;
  }

  const std::uint32_t out_rate =
      options.sample_rate > 0 ? options.sample_rate : audio_stream->audio.sample_rate;
  const std::uint32_t out_ch =
      options.channel_count > 0 ? options.channel_count : audio_stream->audio.channel_count;

  ffmpeg::SampleConverter converter;
  if (const Status conv_st = converter.configure(
          ffmpeg::SampleFormat::f32_planar, audio_stream->audio.sample_rate,
          audio_stream->audio.channel_count, ffmpeg::SampleFormat::f32_interleaved, out_rate,
          out_ch);
      !conv_st.ok()) {
    return conv_st;
  }

  if (options.start > std::chrono::nanoseconds::zero()) {
    static_cast<void>(reader.seek(options.start));
  }

  const std::filesystem::path target_path = core::utf8_to_path(output_path);
  std::error_code ec;
  if (target_path.has_parent_path()) {
    std::filesystem::create_directories(target_path.parent_path(), ec);
    if (ec) {
      return ErrorCode::container_open_failed;
    }
  }
  const std::filesystem::path staged_path = core::utf8_to_path(
      std::string(output_path) + ".mediaflow.part." +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  const bool is_m4a = (options.format == AudioExtractFormat::m4a_aac);
  const bool is_f32 = (options.format == AudioExtractFormat::wav_pcm_f32le);

  std::ofstream wav_file;
  std::uint8_t wav_hdr[44]{};
  std::uint64_t wav_data_bytes = 0;

  std::unique_ptr<ffmpeg::AudioEncoder> aac_encoder;
  std::unique_ptr<ffmpeg::MuxStage> muxer;
  std::vector<float> aac_pending;
  constexpr std::size_t kAacFrameSamples = 1024;

  if (is_m4a) {
    aac_encoder = std::make_unique<ffmpeg::AudioEncoder>();
    ffmpeg::AudioEncoderConfig enc_cfg;
    enc_cfg.sample_rate = out_rate;
    enc_cfg.channel_count = out_ch;
    enc_cfg.bitrate = options.bitrate_bps;
    if (const Status st = aac_encoder->configure(enc_cfg); !st.ok()) {
      return st;
    }
    Expected<hal::AudioStreamParams> params = aac_encoder->stream_params();
    if (!params) {
      return params.error();
    }
    hal::StreamParams sp;
    sp.kind = hal::StreamKind::audio;
    sp.audio = params.value();
    muxer = std::make_unique<ffmpeg::MuxStage>();
    hal::MuxOptions mux_opts;
    mux_opts.fast_start = true;
    if (const Status st = muxer->open(core::path_to_utf8(staged_path), "m4a",
                                      std::span<const hal::StreamParams>(&sp, 1), mux_opts);
        !st.ok()) {
      std::filesystem::remove(staged_path, ec);
      return st;
    }
    if (const Status st = muxer->write_header(); !st.ok()) {
      muxer->close();
      std::filesystem::remove(staged_path, ec);
      return st;
    }
  } else {
    wav_file.open(staged_path, std::ios::binary | std::ios::trunc);
    if (!wav_file) {
      return ErrorCode::container_open_failed;
    }
    wav_file.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));
  }

  std::vector<float> resampled;
  std::vector<std::int16_t> pcm16;
  core::TokenContext tok_ctx;

  auto flush_aac_chunks = [&](bool flush_partial) -> Status {
    while (aac_pending.size() >= kAacFrameSamples * out_ch ||
           (flush_partial && !aac_pending.empty())) {
      const std::size_t frames =
          std::min<std::size_t>(kAacFrameSamples, aac_pending.size() / out_ch);
      const std::size_t sample_count = frames * out_ch;
      if (const Status st = aac_encoder->submit(
              std::span<const float>(aac_pending.data(), sample_count), frames, tok_ctx);
          !st.ok()) {
        return st;
      }
      aac_pending.erase(aac_pending.begin(),
                        aac_pending.begin() + static_cast<std::ptrdiff_t>(sample_count));
      for (;;) {
        Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
        if (!pkt) {
          if (pkt.error() == ErrorCode::not_ready) break;
          return pkt.error();
        }
        pkt.value().stream_index = 0;
        if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
          return st;
        }
      }
    }
    return {};
  };

  auto emit_pcm_block = [&](const ffmpeg::PcmBlock& block) -> Status {
    if (block.frame_count == 0 || !block.samples.valid()) {
      return {};
    }
    const std::chrono::nanoseconds block_dur(
        static_cast<std::int64_t>(block.frame_count) * 1'000'000'000LL /
        static_cast<std::int64_t>(block.sample_rate));
    const std::chrono::nanoseconds block_end = block.pts + block_dur;
    if (block_end <= options.start) {
      return {};
    }
    if (options.end > std::chrono::nanoseconds::zero() && block.pts >= options.end) {
      return ErrorCode::container_eof;
    }

    const std::size_t max_out =
        std::max<std::size_t>(converter.max_output_frames(block.frame_count), 1U);
    resampled.resize(max_out * out_ch);
    const std::span<const float> planar_in(block.samples.as<float>(),
                                           block.frame_count * block.channel_count);
    Expected<std::size_t> got = converter.convert(planar_in, block.frame_count, resampled, max_out);
    if (!got) {
      return got.error();
    }
    std::size_t out_frames = got.value();
    std::size_t skip_frames = 0;
    if (block.pts < options.start) {
      const auto delta_ns = (options.start - block.pts).count();
      skip_frames = static_cast<std::size_t>(
          std::min<std::int64_t>(static_cast<std::int64_t>(out_frames),
                                 delta_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL));
    }
    if (options.end > std::chrono::nanoseconds::zero() && block_end > options.end) {
      const auto keep_ns = std::max<std::int64_t>(0, (options.end - block.pts).count());
      const auto max_keep = static_cast<std::size_t>(
          keep_ns * static_cast<std::int64_t>(out_rate) / 1'000'000'000LL);
      out_frames = std::min(out_frames, max_keep);
    }
    if (skip_frames >= out_frames) {
      return {};
    }
    const std::size_t keep_frames = out_frames - skip_frames;
    const float* start_ptr = resampled.data() + skip_frames * out_ch;
    const std::size_t total_samples = keep_frames * out_ch;

    if (is_m4a) {
      aac_pending.insert(aac_pending.end(), start_ptr, start_ptr + total_samples);
      return flush_aac_chunks(/*flush_partial=*/false);
    }
    if (is_f32) {
      const std::size_t bytes = total_samples * sizeof(float);
      wav_file.write(reinterpret_cast<const char*>(start_ptr), static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    } else {
      pcm16.resize(total_samples);
      for (std::size_t i = 0; i < total_samples; ++i) {
        const float clamped = std::clamp(start_ptr[i], -1.0F, 1.0F);
        pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
      }
      const std::size_t bytes = total_samples * sizeof(std::int16_t);
      wav_file.write(reinterpret_cast<const char*>(pcm16.data()),
                     static_cast<std::streamsize>(bytes));
      wav_data_bytes += bytes;
    }
    return wav_file.good() ? Status{} : Status(ErrorCode::container_write_failed);
  };

  Status run_status{};
  bool reached_end = false;
  while (!reached_end && run_status.ok()) {
    Expected<ffmpeg::EncodedPacket> pkt =
        core::sync_wait(reader.next_packet(hal::StreamKind::audio));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        break;
      }
      run_status = pkt.error();
      break;
    }
    if (const Status sub = decoder.submit_packet(pkt.value()); !sub.ok()) {
      run_status = sub;
      break;
    }
    for (;;) {
      Expected<ffmpeg::PcmBlock> block = core::sync_wait(decoder.retrieve(tok_ctx));
      if (!block) {
        if (block.error() == ErrorCode::not_ready || block.error() == ErrorCode::container_eof) {
          break;
        }
        run_status = block.error();
        break;
      }
      const Status em = emit_pcm_block(block.value());
      if (em.error() == ErrorCode::container_eof) {
        reached_end = true;
        break;
      }
      if (!em.ok()) {
        run_status = em;
        break;
      }
    }
  }

  if (is_m4a) {
    if (run_status.ok()) {
      run_status = flush_aac_chunks(/*flush_partial=*/true);
    }
    if (run_status.ok()) {
      run_status = aac_encoder->flush();
      if (run_status.ok()) {
        for (;;) {
          Expected<ffmpeg::EncodedPacket> pkt = aac_encoder->next_packet(tok_ctx);
          if (!pkt) {
            if (pkt.error() == ErrorCode::not_ready || pkt.error() == ErrorCode::container_eof) {
              break;
            }
            run_status = pkt.error();
            break;
          }
          pkt.value().stream_index = 0;
          if (const Status st = muxer->submit_packet(pkt.value()); !st.ok()) {
            run_status = st;
            break;
          }
        }
      }
    }
    if (run_status.ok()) {
      run_status = muxer->write_trailer();
    }
    muxer->close();
    muxer.reset();
    aac_encoder.reset();
  } else {
    if (run_status.ok()) {
      const std::uint16_t bits = is_f32 ? 32U : 16U;
      const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;
      const auto data_u32 = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(wav_data_bytes, 0xFFFFFFFFULL - 36ULL));
      const std::uint32_t riff_size = 36U + data_u32;
      const std::uint32_t fmt_size = 16U;
      const auto ch_u16 = static_cast<std::uint16_t>(out_ch);
      const auto block_align = static_cast<std::uint16_t>(out_ch * (bits / 8U));
      const std::uint32_t byte_rate = out_rate * block_align;
      std::memcpy(wav_hdr + 0, "RIFF", 4);
      std::memcpy(wav_hdr + 4, &riff_size, 4);
      std::memcpy(wav_hdr + 8, "WAVE", 4);
      std::memcpy(wav_hdr + 12, "fmt ", 4);
      std::memcpy(wav_hdr + 16, &fmt_size, 4);
      std::memcpy(wav_hdr + 20, &fmt_tag, 2);
      std::memcpy(wav_hdr + 22, &ch_u16, 2);
      std::memcpy(wav_hdr + 24, &out_rate, 4);
      std::memcpy(wav_hdr + 28, &byte_rate, 4);
      std::memcpy(wav_hdr + 32, &block_align, 2);
      std::memcpy(wav_hdr + 34, &bits, 2);
      std::memcpy(wav_hdr + 36, "data", 4);
      std::memcpy(wav_hdr + 40, &data_u32, 4);
      wav_file.seekp(0, std::ios::beg);
      wav_file.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));
      wav_file.flush();
      if (!wav_file.good()) {
        run_status = ErrorCode::container_write_failed;
      }
    }
    wav_file.close();
  }

  if (!run_status.ok()) {
    std::filesystem::remove(staged_path, ec);
    return run_status;
  }
  return atomic_replace_path(staged_path, target_path);
}

Status extract_frame(std::string_view media_path, std::chrono::nanoseconds pts,
                     std::string_view output_path, const GrabSaveOptions& options,
                     FrameExtractMode mode) {
  if (mode == FrameExtractMode::nearest_keyframe) {
    const Expected<MediaProbe> probed = probe_media(media_path);
    if (probed && probed.value().kind == MediaKind::video) {
      KeyframeReaderSession kf;
      if (const Status opened = kf.open(media_path); !opened.ok()) {
        return opened;
      }
      GrabOptions grab_opts = options.grab;
      if (options.format == hal::ImageEncodeFormat::yuv420p) {
        grab_opts.align_even = true;
      }
      Expected<GrabbedFrame> frame = kf.grab_nearest_keyframe(pts, grab_opts);
      if (!frame) {
        return frame.error();
      }
      return save_grabbed_frame(frame.value(), output_path, options);
    }
  }

  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save(pts, output_path, options);
}

Expected<std::vector<std::string>> extract_frames(
    std::string_view media_path, const std::vector<std::chrono::nanoseconds>& timestamps,
    std::string_view output_dir, std::string_view prefix, const GrabSaveOptions& options,
    FrameExtractMode mode) {
  if (mode == FrameExtractMode::nearest_keyframe) {
    if (output_dir.empty() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }
    const Expected<MediaProbe> probed = probe_media(media_path);
    if (probed && probed.value().kind == MediaKind::video) {
      KeyframeReaderSession kf;
      if (const Status opened = kf.open(media_path); !opened.ok()) {
        return opened.error();
      }
      GrabOptions grab_opts = options.grab;
      if (options.format == hal::ImageEncodeFormat::yuv420p) {
        grab_opts.align_even = true;
      }
      const std::string ext = format_extension(options.format);
      std::vector<std::string> paths;
      paths.reserve(timestamps.size());
      for (std::size_t idx = 0; idx < timestamps.size(); ++idx) {
        Expected<GrabbedFrame> frame = kf.grab_nearest_keyframe(timestamps[idx], grab_opts);
        if (!frame) {
          return frame.error();
        }
        char num_buf[32];
        std::snprintf(num_buf, sizeof(num_buf), "%04zu", idx);
        std::string file_path(output_dir);
        if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
          file_path.push_back('/');
        }
        file_path += prefix;
        file_path += num_buf;
        file_path += ext;
        if (const Status saved = save_grabbed_frame(frame.value(), file_path, options);
            !saved.ok()) {
          return saved.error();
        }
        paths.push_back(std::move(file_path));
      }
      return paths;
    }
  }

  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save_batch(timestamps, output_dir, prefix, options);
}

Status extract_contact_sheet(std::string_view media_path, std::string_view output_path,
                             const ContactSheetOptions& options, FrameExtractMode mode) {
  if (mode == FrameExtractMode::nearest_keyframe) {
    if (output_path.empty() || options.columns == 0 || options.rows == 0) {
      return ErrorCode::invalid_argument;
    }
    const Expected<MediaProbe> probed = probe_media(media_path);
    if (probed && probed.value().kind == MediaKind::video) {
      KeyframeReaderSession kf;
      if (const Status opened = kf.open(media_path); !opened.ok()) {
        return opened;
      }

      std::vector<std::chrono::nanoseconds> targets = options.timestamps;
      if (targets.empty()) {
        const std::chrono::nanoseconds range_start =
            std::max(std::chrono::nanoseconds::zero(), options.start);
        const std::chrono::nanoseconds range_end =
            options.end > std::chrono::nanoseconds::zero()
                ? std::min(options.end, kf.duration())
                : kf.duration();
        if (range_end <= range_start) {
          return ErrorCode::invalid_argument;
        }
        const std::size_t total_cells =
            static_cast<std::size_t>(options.columns) * static_cast<std::size_t>(options.rows);
        const std::chrono::nanoseconds last_valid =
            range_end - range_start > std::chrono::milliseconds(1)
                ? (range_end - std::chrono::milliseconds(1))
                : range_start;
        targets.reserve(total_cells);
        for (std::size_t i = 0; i < total_cells; ++i) {
          const double frac =
              total_cells > 1 ? static_cast<double>(i) / static_cast<double>(total_cells - 1) : 0.0;
          const auto offset_ns = static_cast<std::int64_t>(
              std::llround(static_cast<double>((last_valid - range_start).count()) * frac));
          targets.push_back(range_start + std::chrono::nanoseconds(offset_ns));
        }
      }

      const GrabSize cell_size =
          resolve_grab_size(options.cell_width, options.cell_height, kf.width(), kf.height(),
                            /*align_even=*/false);
      if (cell_size.width == 0 || cell_size.height == 0) {
        return ErrorCode::invalid_argument;
      }

      const std::uint32_t cols = options.columns;
      const std::uint32_t rows = std::max<std::uint32_t>(
          options.rows, static_cast<std::uint32_t>((targets.size() + cols - 1U) / cols));
      const std::uint32_t pad = options.padding;
      std::uint32_t sheet_w = cols * cell_size.width + (cols + 1U) * pad;
      std::uint32_t sheet_h = rows * cell_size.height + (rows + 1U) * pad;
      if (options.format == hal::ImageEncodeFormat::yuv420p) {
        sheet_w = (sheet_w + 1U) & ~1U;
        sheet_h = (sheet_h + 1U) & ~1U;
      }

      std::vector<std::uint8_t> canvas(static_cast<std::size_t>(sheet_w) * sheet_h * 4U, 0);
      auto* words = reinterpret_cast<std::uint32_t*>(canvas.data());
      std::fill_n(words, static_cast<std::size_t>(sheet_w) * sheet_h, 0xFF181818U);

      GrabOptions cell_grab;
      cell_grab.width = cell_size.width;
      cell_grab.height = cell_size.height;
      cell_grab.fill_mode = options.fill_mode;

      // 记录上一次命中的关键帧，相邻点位落在同一长 GOP 内时直接复用，同时印出真实关键帧 PTS。
      std::optional<GrabbedFrame> last_kf;
      for (std::size_t idx = 0; idx < targets.size(); ++idx) {
        Expected<GrabbedFrame> frame = kf.grab_nearest_keyframe(targets[idx], cell_grab);
        if (!frame) {
          return frame.error();
        }
        last_kf = std::move(frame.value());
        const auto col = static_cast<std::uint32_t>(idx % cols);
        const auto row = static_cast<std::uint32_t>(idx / cols);
        const std::uint32_t dst_x = pad + col * (cell_size.width + pad);
        const std::uint32_t dst_y = pad + row * (cell_size.height + pad);

        for (std::uint32_t y = 0; y < cell_size.height; ++y) {
          std::memcpy(
              canvas.data() + (static_cast<std::size_t>(dst_y + y) * sheet_w + dst_x) * 4U,
              last_kf->pixels.data() + static_cast<std::size_t>(y) * last_kf->stride,
              static_cast<std::size_t>(cell_size.width) * 4U);
        }
        if (options.draw_timecode) {
          draw_timecode_badge(canvas.data(), sheet_w, sheet_h, dst_x + 4U, dst_y + 4U,
                              cell_size.width > 8U ? cell_size.width - 8U : cell_size.width,
                              cell_size.height > 8U ? cell_size.height - 8U : cell_size.height,
                              format_short_timecode(last_kf->pts));
        }
      }

      ffmpeg::FFmpegSoftImageEncoder encoder;
      hal::ImageInput input;
      input.data = canvas.data();
      input.width = sheet_w;
      input.height = sheet_h;
      input.stride = sheet_w * 4U;
      input.format = hal::PixelFormat::bgra8;

      hal::ImageEncodeOptions enc_opts;
      enc_opts.format = options.format;
      enc_opts.jpeg_quality = options.jpeg_quality;
      return encoder.encode_to_file(input, output_path, enc_opts);
    }
  }

  Expected<std::unique_ptr<GrabSession>> session = open_single_asset_grabber(media_path);
  if (!session) {
    return session.error();
  }
  return session.value()->editor->grabber().save_contact_sheet(output_path, options);
}

Expected<std::vector<ExtractedFrameInfo>> extract_keyframes(
    std::string_view media_path, std::string_view output_dir, std::string_view prefix,
    const KeyframeExtractOptions& options) {
  if (media_path.empty() || output_dir.empty() ||
      options.start < std::chrono::nanoseconds::zero() ||
      options.min_interval < std::chrono::nanoseconds::zero()) {
    return ErrorCode::invalid_argument;
  }
  if (options.end > std::chrono::nanoseconds::zero() && options.end <= options.start) {
    return ErrorCode::invalid_argument;
  }

  KeyframeReaderSession kf;
  if (const Status opened = kf.open(media_path); !opened.ok()) {
    return opened.error();
  }
  if (options.start > std::chrono::nanoseconds::zero()) {
    if (const Status sought = kf.reader().seek(options.start); !sought.ok()) {
      return sought.error();
    }
  }

  GrabOptions grab_opts = options.save.grab;
  if (options.save.format == hal::ImageEncodeFormat::yuv420p) {
    grab_opts.align_even = true;
  }
  const std::string ext = format_extension(options.save.format);

  std::vector<ExtractedFrameInfo> results;
  std::optional<std::chrono::nanoseconds> last_emitted_pts;
  std::size_t idx = 0;

  for (;;) {
    if (options.max_frames > 0 && results.size() >= options.max_frames) {
      break;
    }
    Expected<ffmpeg::EncodedPacket> pkt =
        core::sync_wait(kf.reader().next_packet(hal::StreamKind::video));
    if (!pkt) {
      if (pkt.error() == ErrorCode::container_eof) {
        break;
      }
      return pkt.error();
    }
    // 仅处理关键帧包，跳过全部 P/B 帧（零解码开销）。
    if (!pkt.value().is_key_frame) {
      continue;
    }
    if (pkt.value().pts < options.start) {
      continue;
    }
    if (options.end > std::chrono::nanoseconds::zero() && pkt.value().pts >= options.end) {
      break;
    }
    if (last_emitted_pts.has_value() &&
        (pkt.value().pts - *last_emitted_pts) < options.min_interval) {
      continue;
    }

    Expected<GrabbedFrame> frame = kf.decode_single_keyframe_packet(pkt.value(), grab_opts);
    if (!frame) {
      return frame.error();
    }

    char num_buf[32];
    std::snprintf(num_buf, sizeof(num_buf), "%04zu", idx++);
    std::string file_path(output_dir);
    if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
      file_path.push_back('/');
    }
    file_path += prefix;
    file_path += num_buf;
    file_path += ext;

    if (const Status saved = save_grabbed_frame(frame.value(), file_path, options.save);
        !saved.ok()) {
      return saved.error();
    }
    last_emitted_pts = frame.value().pts;
    results.push_back(ExtractedFrameInfo{std::move(file_path), frame.value().pts,
                                         frame.value().width, frame.value().height});
  }
  return results;
}

}  // namespace mediaflow::editor
