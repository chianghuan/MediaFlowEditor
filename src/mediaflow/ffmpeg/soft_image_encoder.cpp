// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_image_encoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

#include "mediaflow/core/platform/atomic_file.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace mediaflow::ffmpeg {

namespace {

using core::ErrorCode;

struct CodecGuard {
  AVCodecContext* ctx = nullptr;
  ~CodecGuard() {
    if (ctx != nullptr) {
      avcodec_free_context(&ctx);
    }
  }
};

struct FrameGuard {
  AVFrame* frame = nullptr;
  ~FrameGuard() {
    if (frame != nullptr) {
      av_frame_free(&frame);
    }
  }
};

struct PacketGuard {
  AVPacket* pkt = nullptr;
  ~PacketGuard() {
    if (pkt != nullptr) {
      av_packet_free(&pkt);
    }
  }
};

std::uint8_t clamp_u8(int v) noexcept {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<std::uint8_t>(v);
}

void read_rgb_a(const std::uint8_t* px, hal::PixelFormat fmt, int& r, int& g, int& b,
                int& a) noexcept {
  if (fmt == hal::PixelFormat::rgba8) {
    r = px[0];
    g = px[1];
    b = px[2];
    a = px[3];
  } else {
    b = px[0];
    g = px[1];
    r = px[2];
    a = px[3];
  }
}

void convert_to_yuv420p(const hal::ImageInput& image, bool bt709, bool full_range,
                        std::uint8_t* y_plane, int y_stride, std::uint8_t* u_plane, int u_stride,
                        std::uint8_t* v_plane, int v_stride) {
  const std::uint32_t w = image.width;
  const std::uint32_t h = image.height;
  const std::uint32_t uv_w = (w + 1U) / 2U;
  const std::uint32_t uv_h = (h + 1U) / 2U;

  const double kr = bt709 ? 0.2126 : 0.2990;
  const double kg = bt709 ? 0.7152 : 0.5870;
  const double kb = bt709 ? 0.0722 : 0.1140;

  for (std::uint32_t y = 0; y < h; ++y) {
    const std::uint8_t* src_row = image.data + static_cast<std::size_t>(y) * image.stride;
    std::uint8_t* dst_y = y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(y_stride);
    for (std::uint32_t x = 0; x < w; ++x) {
      int r = 0, g = 0, b = 0, a = 255;
      read_rgb_a(src_row + x * 4U, image.format, r, g, b, a);
      const double y_norm = kr * r + kg * g + kb * b;
      const double y_val = full_range ? y_norm : (16.0 + y_norm * (219.0 / 255.0));
      dst_y[x] = clamp_u8(static_cast<int>(std::lround(y_val)));
    }
  }

  for (std::uint32_t cy = 0; cy < uv_h; ++cy) {
    const std::uint32_t y0 = cy * 2U;
    const std::uint32_t y1 = std::min(y0 + 1U, h - 1U);
    const std::uint8_t* row0 = image.data + static_cast<std::size_t>(y0) * image.stride;
    const std::uint8_t* row1 = image.data + static_cast<std::size_t>(y1) * image.stride;
    std::uint8_t* dst_u =
        u_plane + static_cast<std::size_t>(cy) * static_cast<std::size_t>(u_stride);
    std::uint8_t* dst_v =
        v_plane + static_cast<std::size_t>(cy) * static_cast<std::size_t>(v_stride);
    for (std::uint32_t cx = 0; cx < uv_w; ++cx) {
      const std::uint32_t x0 = cx * 2U;
      const std::uint32_t x1 = std::min(x0 + 1U, w - 1U);
      int r0 = 0, g0 = 0, b0 = 0, a0 = 255;
      int r1 = 0, g1 = 0, b1 = 0, a1 = 255;
      int r2 = 0, g2 = 0, b2 = 0, a2 = 255;
      int r3 = 0, g3 = 0, b3 = 0, a3 = 255;
      read_rgb_a(row0 + x0 * 4U, image.format, r0, g0, b0, a0);
      read_rgb_a(row0 + x1 * 4U, image.format, r1, g1, b1, a1);
      read_rgb_a(row1 + x0 * 4U, image.format, r2, g2, b2, a2);
      read_rgb_a(row1 + x1 * 4U, image.format, r3, g3, b3, a3);

      const double r = 0.25 * (r0 + r1 + r2 + r3);
      const double g = 0.25 * (g0 + g1 + g2 + g3);
      const double b = 0.25 * (b0 + b1 + b2 + b3);
      const double y_norm = kr * r + kg * g + kb * b;
      const double cb = (b - y_norm) / (2.0 * (1.0 - kb));
      const double cr = (r - y_norm) / (2.0 * (1.0 - kr));
      const double u_val = full_range ? (128.0 + cb) : (128.0 + cb * (224.0 / 255.0));
      const double v_val = full_range ? (128.0 + cr) : (128.0 + cr * (224.0 / 255.0));
      dst_u[cx] = clamp_u8(static_cast<int>(std::lround(u_val)));
      dst_v[cx] = clamp_u8(static_cast<int>(std::lround(v_val)));
    }
  }
}

core::Expected<std::vector<std::uint8_t>> encode_bmp(const hal::ImageInput& image) {
  const std::uint32_t w = image.width;
  const std::uint32_t h = image.height;
  const std::uint64_t pixel_bytes_64 = static_cast<std::uint64_t>(w) * h * 4U;
  if (pixel_bytes_64 > 0x7FFFFFFFU) {
    return ErrorCode::invalid_argument;
  }
  const auto pixel_bytes = static_cast<std::uint32_t>(pixel_bytes_64);
  const std::uint32_t file_size = 54U + pixel_bytes;

  std::vector<std::uint8_t> out(file_size, 0);
  out[0] = 'B';
  out[1] = 'M';
  std::memcpy(out.data() + 2, &file_size, 4);
  const std::uint32_t offset = 54U;
  std::memcpy(out.data() + 10, &offset, 4);
  const std::uint32_t dib_size = 40U;
  std::memcpy(out.data() + 14, &dib_size, 4);
  const auto w_i32 = static_cast<std::int32_t>(w);
  const auto h_i32 = -static_cast<std::int32_t>(h);  // 自顶向下扫描行
  std::memcpy(out.data() + 18, &w_i32, 4);
  std::memcpy(out.data() + 22, &h_i32, 4);
  const std::uint16_t planes = 1;
  const std::uint16_t bpp = 32;
  std::memcpy(out.data() + 26, &planes, 2);
  std::memcpy(out.data() + 28, &bpp, 2);
  std::memcpy(out.data() + 34, &pixel_bytes, 4);

  std::uint8_t* dst = out.data() + 54U;
  for (std::uint32_t y = 0; y < h; ++y) {
    const std::uint8_t* src_row = image.data + static_cast<std::size_t>(y) * image.stride;
    std::uint8_t* dst_row = dst + static_cast<std::size_t>(y) * w * 4U;
    if (image.format == hal::PixelFormat::bgra8) {
      std::memcpy(dst_row, src_row, static_cast<std::size_t>(w) * 4U);
    } else {
      for (std::uint32_t x = 0; x < w; ++x) {
        dst_row[x * 4 + 0] = src_row[x * 4 + 2];
        dst_row[x * 4 + 1] = src_row[x * 4 + 1];
        dst_row[x * 4 + 2] = src_row[x * 4 + 0];
        dst_row[x * 4 + 3] = src_row[x * 4 + 3];
      }
    }
  }
  return out;
}

core::Expected<std::vector<std::uint8_t>> encode_yuv420p_raw(
    const hal::ImageInput& image, const hal::ImageEncodeOptions& options) {
  if ((image.width % 2U) != 0U || (image.height % 2U) != 0U) {
    return ErrorCode::invalid_argument;
  }
  const std::size_t y_bytes = static_cast<std::size_t>(image.width) * image.height;
  const std::size_t uv_w = image.width / 2U;
  const std::size_t uv_h = image.height / 2U;
  const std::size_t uv_bytes = uv_w * uv_h;
  std::vector<std::uint8_t> out(y_bytes + uv_bytes * 2U);

  const bool bt709 = (options.color.matrix != hal::MatrixCoefficients::bt601);
  const bool full_range = (options.color.range == hal::ColorRange::full);
  convert_to_yuv420p(image, bt709, full_range, out.data(), static_cast<int>(image.width),
                     out.data() + y_bytes, static_cast<int>(uv_w),
                     out.data() + y_bytes + uv_bytes, static_cast<int>(uv_w));
  return out;
}

core::Expected<std::vector<std::uint8_t>> encode_png(const hal::ImageInput& image) {
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
  if (codec == nullptr) {
    return ErrorCode::unsupported_format;
  }
  CodecGuard ctx;
  ctx.ctx = avcodec_alloc_context3(codec);
  if (ctx.ctx == nullptr) {
    return ErrorCode::encode_failed;
  }
  ctx.ctx->width = static_cast<int>(image.width);
  ctx.ctx->height = static_cast<int>(image.height);
  ctx.ctx->pix_fmt = AV_PIX_FMT_RGBA;
  ctx.ctx->time_base = AVRational{1, 25};
  if (avcodec_open2(ctx.ctx, codec, nullptr) < 0) {
    return ErrorCode::encode_failed;
  }

  FrameGuard frame;
  frame.frame = av_frame_alloc();
  if (frame.frame == nullptr) {
    return ErrorCode::encode_failed;
  }
  frame.frame->format = AV_PIX_FMT_RGBA;
  frame.frame->width = static_cast<int>(image.width);
  frame.frame->height = static_cast<int>(image.height);
  frame.frame->pts = 0;
  if (av_frame_get_buffer(frame.frame, 0) < 0) {
    return ErrorCode::encode_failed;
  }

  for (std::uint32_t y = 0; y < image.height; ++y) {
    const std::uint8_t* src_row = image.data + static_cast<std::size_t>(y) * image.stride;
    std::uint8_t* dst_row =
        frame.frame->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.frame->linesize[0]);
    if (image.format == hal::PixelFormat::rgba8) {
      std::memcpy(dst_row, src_row, static_cast<std::size_t>(image.width) * 4U);
    } else {
      for (std::uint32_t x = 0; x < image.width; ++x) {
        dst_row[x * 4 + 0] = src_row[x * 4 + 2];
        dst_row[x * 4 + 1] = src_row[x * 4 + 1];
        dst_row[x * 4 + 2] = src_row[x * 4 + 0];
        dst_row[x * 4 + 3] = src_row[x * 4 + 3];
      }
    }
  }

  PacketGuard pkt;
  pkt.pkt = av_packet_alloc();
  if (pkt.pkt == nullptr) {
    return ErrorCode::encode_failed;
  }
  if (avcodec_send_frame(ctx.ctx, frame.frame) < 0) {
    return ErrorCode::encode_failed;
  }
  int ret = avcodec_receive_packet(ctx.ctx, pkt.pkt);
  if (ret == AVERROR(EAGAIN)) {
    static_cast<void>(avcodec_send_frame(ctx.ctx, nullptr));
    ret = avcodec_receive_packet(ctx.ctx, pkt.pkt);
  }
  if (ret < 0) {
    return ErrorCode::encode_failed;
  }
  return std::vector<std::uint8_t>(pkt.pkt->data, pkt.pkt->data + pkt.pkt->size);
}

core::Expected<std::vector<std::uint8_t>> encode_jpeg(
    const hal::ImageInput& image, const hal::ImageEncodeOptions& options) {
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
  if (codec == nullptr) {
    return ErrorCode::unsupported_format;
  }
  CodecGuard ctx;
  ctx.ctx = avcodec_alloc_context3(codec);
  if (ctx.ctx == nullptr) {
    return ErrorCode::encode_failed;
  }
  ctx.ctx->width = static_cast<int>(image.width);
  ctx.ctx->height = static_cast<int>(image.height);
  ctx.ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
  ctx.ctx->color_range = AVCOL_RANGE_JPEG;
  ctx.ctx->time_base = AVRational{1, 25};
  ctx.ctx->flags |= AV_CODEC_FLAG_QSCALE;
  const int quality = std::clamp(options.jpeg_quality, 1, 100);
  // 线性映射到 FFmpeg MJPEG 量化阶 [2, 31]（值越小画质越高）。
  const int qscale = std::clamp(static_cast<int>(std::lround(31.0 - (quality - 1) * 29.0 / 99.0)),
                                2, 31);
  ctx.ctx->global_quality = FF_QP2LAMBDA * qscale;
  if (avcodec_open2(ctx.ctx, codec, nullptr) < 0) {
    return ErrorCode::encode_failed;
  }

  FrameGuard frame;
  frame.frame = av_frame_alloc();
  if (frame.frame == nullptr) {
    return ErrorCode::encode_failed;
  }
  frame.frame->format = AV_PIX_FMT_YUVJ420P;
  frame.frame->width = static_cast<int>(image.width);
  frame.frame->height = static_cast<int>(image.height);
  frame.frame->color_range = AVCOL_RANGE_JPEG;
  frame.frame->quality = ctx.ctx->global_quality;
  frame.frame->pts = 0;
  if (av_frame_get_buffer(frame.frame, 0) < 0) {
    return ErrorCode::encode_failed;
  }

  convert_to_yuv420p(image, /*bt709=*/false, /*full_range=*/true, frame.frame->data[0],
                     frame.frame->linesize[0], frame.frame->data[1], frame.frame->linesize[1],
                     frame.frame->data[2], frame.frame->linesize[2]);

  PacketGuard pkt;
  pkt.pkt = av_packet_alloc();
  if (pkt.pkt == nullptr) {
    return ErrorCode::encode_failed;
  }
  if (avcodec_send_frame(ctx.ctx, frame.frame) < 0) {
    return ErrorCode::encode_failed;
  }
  int ret = avcodec_receive_packet(ctx.ctx, pkt.pkt);
  if (ret == AVERROR(EAGAIN)) {
    static_cast<void>(avcodec_send_frame(ctx.ctx, nullptr));
    ret = avcodec_receive_packet(ctx.ctx, pkt.pkt);
  }
  if (ret < 0) {
    return ErrorCode::encode_failed;
  }
  return std::vector<std::uint8_t>(pkt.pkt->data, pkt.pkt->data + pkt.pkt->size);
}

}  // namespace

core::Expected<std::vector<std::uint8_t>> FFmpegSoftImageEncoder::encode_to_memory(
    const hal::ImageInput& image, const hal::ImageEncodeOptions& options) {
  if (image.data == nullptr || image.width == 0 || image.height == 0) {
    return ErrorCode::invalid_argument;
  }
  if (image.format != hal::PixelFormat::bgra8 && image.format != hal::PixelFormat::rgba8) {
    return ErrorCode::unsupported_format;
  }
  hal::ImageInput normalized = image;
  if (normalized.stride == 0) {
    normalized.stride = normalized.width * 4U;
  }
  if (normalized.stride < normalized.width * 4U) {
    return ErrorCode::invalid_argument;
  }

  switch (options.format) {
    case hal::ImageEncodeFormat::png:
      return encode_png(normalized);
    case hal::ImageEncodeFormat::jpeg:
      return encode_jpeg(normalized, options);
    case hal::ImageEncodeFormat::bmp:
      return encode_bmp(normalized);
    case hal::ImageEncodeFormat::yuv420p:
      return encode_yuv420p_raw(normalized, options);
  }
  return ErrorCode::unsupported_format;
}

core::Status FFmpegSoftImageEncoder::encode_to_file(const hal::ImageInput& image,
                                                    std::string_view path,
                                                    const hal::ImageEncodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }
  core::Expected<std::vector<std::uint8_t>> encoded = encode_to_memory(image, options);
  if (!encoded) {
    return encoded.error();
  }
  return core::atomic_write_file(path, encoded.value());
}

}  // namespace mediaflow::ffmpeg
