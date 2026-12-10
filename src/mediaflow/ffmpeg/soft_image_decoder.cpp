// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_image_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace mediaflow::ffmpeg {

namespace {

using core::ErrorCode;

struct FormatGuard {
  AVFormatContext* ctx = nullptr;
  ~FormatGuard() {
    if (ctx != nullptr) {
      avformat_close_input(&ctx);
    }
  }
};

struct CodecGuard {
  AVCodecContext* ctx = nullptr;
  ~CodecGuard() {
    if (ctx != nullptr) {
      avcodec_free_context(&ctx);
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

struct FrameGuard {
  AVFrame* frame = nullptr;
  ~FrameGuard() {
    if (frame != nullptr) {
      av_frame_free(&frame);
    }
  }
};

std::uint8_t clamp_u8(int value) noexcept {
  if (value < 0) return 0;
  if (value > 255) return 255;
  return static_cast<std::uint8_t>(value);
}

// 从 DisplayMatrix 计算顺时针旋转角度（0 / 90 / 180 / 270）。
int resolve_rotation_cw(const AVFrame* frame, const AVStream* stream) noexcept {
  const std::int32_t* matrix = nullptr;
  if (const AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
      sd != nullptr && sd->size >= static_cast<std::size_t>(9 * sizeof(std::int32_t))) {
    matrix = reinterpret_cast<const std::int32_t*>(sd->data);
  } else if (stream != nullptr && stream->codecpar != nullptr) {
    const AVPacketSideData* psd = av_packet_side_data_get(
        stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX);
    if (psd != nullptr && psd->size >= static_cast<std::size_t>(9 * sizeof(std::int32_t))) {
      matrix = reinterpret_cast<const std::int32_t*>(psd->data);
    }
  }
  if (matrix == nullptr) {
    return 0;
  }
  // av_display_rotation_get 返回需要逆时针补偿的角度，取反得到顺时针旋转角。
  const double ccw = av_display_rotation_get(matrix);
  if (!std::isfinite(ccw)) {
    return 0;
  }
  const int rounded = static_cast<int>(std::llround(-ccw));
  const int norm = ((rounded % 360) + 360) % 360;
  if (norm >= 45 && norm < 135) return 90;
  if (norm >= 135 && norm < 225) return 180;
  if (norm >= 225 && norm < 315) return 270;
  return 0;
}

bool convert_yuv_to_bgra(const AVFrame* frame, std::vector<std::uint8_t>& bgra) {
  const int w = frame->width;
  const int h = frame->height;
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(frame->format);

  int shift_x = 0;
  int shift_y = 0;
  bool has_alpha = false;
  bool full_range = (frame->color_range == AVCOL_RANGE_JPEG);
  switch (fmt) {
    case AV_PIX_FMT_YUVJ420P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV420P:
      shift_x = 1;
      shift_y = 1;
      break;
    case AV_PIX_FMT_YUVA420P:
      shift_x = 1;
      shift_y = 1;
      has_alpha = true;
      break;
    case AV_PIX_FMT_YUVJ422P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV422P:
      shift_x = 1;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVJ444P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV444P:
      shift_x = 0;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVA444P:
      shift_x = 0;
      shift_y = 0;
      has_alpha = true;
      break;
    default:
      return false;
  }

  const bool bt709 = (frame->colorspace == AVCOL_SPC_BT709);
  bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  for (int y = 0; y < h; ++y) {
    const std::uint8_t* y_row = frame->data[0] + y * frame->linesize[0];
    const std::uint8_t* u_row = frame->data[1] + (y >> shift_y) * frame->linesize[1];
    const std::uint8_t* v_row = frame->data[2] + (y >> shift_y) * frame->linesize[2];
    const std::uint8_t* a_row =
        has_alpha && frame->data[3] != nullptr ? (frame->data[3] + y * frame->linesize[3]) : nullptr;
    std::uint8_t* dst = bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;

    for (int x = 0; x < w; ++x) {
      const int cx = x >> shift_x;
      const double yv = full_range ? static_cast<double>(y_row[x])
                                   : (static_cast<double>(y_row[x]) - 16.0) * (255.0 / 219.0);
      const double uv = full_range ? (static_cast<double>(u_row[cx]) - 128.0)
                                   : (static_cast<double>(u_row[cx]) - 128.0) * (255.0 / 224.0);
      const double vv = full_range ? (static_cast<double>(v_row[cx]) - 128.0)
                                   : (static_cast<double>(v_row[cx]) - 128.0) * (255.0 / 224.0);

      double r = 0.0;
      double g = 0.0;
      double b = 0.0;
      if (bt709) {
        r = yv + 1.5748 * vv;
        g = yv - 0.1873 * uv - 0.4681 * vv;
        b = yv + 1.8556 * uv;
      } else {
        r = yv + 1.402 * vv;
        g = yv - 0.344136 * uv - 0.714136 * vv;
        b = yv + 1.772 * uv;
      }

      dst[x * 4 + 0] = clamp_u8(static_cast<int>(std::lround(b)));
      dst[x * 4 + 1] = clamp_u8(static_cast<int>(std::lround(g)));
      dst[x * 4 + 2] = clamp_u8(static_cast<int>(std::lround(r)));
      dst[x * 4 + 3] = a_row != nullptr ? a_row[x] : 255U;
    }
  }
  return true;
}

bool convert_frame_to_bgra(const AVFrame* frame, std::vector<std::uint8_t>& bgra) {
  if (frame == nullptr || frame->width <= 0 || frame->height <= 0) {
    return false;
  }
  const int w = frame->width;
  const int h = frame->height;
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(frame->format);
  bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  switch (fmt) {
    case AV_PIX_FMT_BGRA:
      for (int y = 0; y < h; ++y) {
        std::memcpy(bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U,
                    frame->data[0] + y * frame->linesize[0],
                    static_cast<std::size_t>(w) * 4U);
      }
      return true;
    case AV_PIX_FMT_BGR0:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 0];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_RGBA:
    case AV_PIX_FMT_RGB0: {
      const bool has_alpha = (fmt == AV_PIX_FMT_RGBA);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 2];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 0];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 3] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_0RGB: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ARGB);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 3];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 1];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_0BGR: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ABGR);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 1];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 3];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGB24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 2];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 0];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_BGR24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 0];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_GRAY8:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t g = src[x];
          dst[x * 4 + 0] = g;
          dst[x * 4 + 1] = g;
          dst[x * 4 + 2] = g;
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_YA8:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t g = src[x * 2 + 0];
          dst[x * 4 + 0] = g;
          dst[x * 4 + 1] = g;
          dst[x * 4 + 2] = g;
          dst[x * 4 + 3] = src[x * 2 + 1];
        }
      }
      return true;
    case AV_PIX_FMT_PAL8: {
      const auto* palette = reinterpret_cast<const std::uint32_t*>(frame->data[1]);
      if (palette == nullptr) {
        return false;
      }
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          // FFmpeg PAL8 调色板按本机字节序存为 0xAARRGGBB。
          const std::uint32_t entry = palette[src[x]];
          dst[x * 4 + 0] = static_cast<std::uint8_t>(entry & 0xFFU);
          dst[x * 4 + 1] = static_cast<std::uint8_t>((entry >> 8U) & 0xFFU);
          dst[x * 4 + 2] = static_cast<std::uint8_t>((entry >> 16U) & 0xFFU);
          dst[x * 4 + 3] = static_cast<std::uint8_t>((entry >> 24U) & 0xFFU);
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGBA64BE:
    case AV_PIX_FMT_RGBA64LE: {
      const bool be = (fmt == AV_PIX_FMT_RGBA64BE);
      const int hi_off = be ? 0 : 1;
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t* px = src + x * 8;
          dst[x * 4 + 0] = px[4 + hi_off];
          dst[x * 4 + 1] = px[2 + hi_off];
          dst[x * 4 + 2] = px[0 + hi_off];
          dst[x * 4 + 3] = px[6 + hi_off];
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGB48BE:
    case AV_PIX_FMT_RGB48LE: {
      const bool be = (fmt == AV_PIX_FMT_RGB48BE);
      const int hi_off = be ? 0 : 1;
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t* px = src + x * 6;
          dst[x * 4 + 0] = px[4 + hi_off];
          dst[x * 4 + 1] = px[2 + hi_off];
          dst[x * 4 + 2] = px[0 + hi_off];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    }
    default:
      return convert_yuv_to_bgra(frame, bgra);
  }
}

void rotate_bgra(std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height,
                 int rotation_cw) {
  if (rotation_cw == 0) {
    return;
  }
  const std::uint32_t src_w = width;
  const std::uint32_t src_h = height;
  const std::uint32_t dst_w = (rotation_cw == 90 || rotation_cw == 270) ? src_h : src_w;
  const std::uint32_t dst_h = (rotation_cw == 90 || rotation_cw == 270) ? src_w : src_h;
  std::vector<std::uint8_t> rotated(static_cast<std::size_t>(dst_w) *
                                    static_cast<std::size_t>(dst_h) * 4U);
  for (std::uint32_t y = 0; y < src_h; ++y) {
    for (std::uint32_t x = 0; x < src_w; ++x) {
      std::uint32_t dx = x;
      std::uint32_t dy = y;
      if (rotation_cw == 90) {
        dx = src_h - 1U - y;
        dy = x;
      } else if (rotation_cw == 180) {
        dx = src_w - 1U - x;
        dy = src_h - 1U - y;
      } else if (rotation_cw == 270) {
        dx = y;
        dy = src_w - 1U - x;
      }
      const std::size_t src_idx =
          (static_cast<std::size_t>(y) * src_w + static_cast<std::size_t>(x)) * 4U;
      const std::size_t dst_idx =
          (static_cast<std::size_t>(dy) * dst_w + static_cast<std::size_t>(dx)) * 4U;
      std::memcpy(rotated.data() + dst_idx, pixels.data() + src_idx, 4U);
    }
  }
  pixels = std::move(rotated);
  width = dst_w;
  height = dst_h;
}

void downsample_bgra(std::vector<std::uint8_t>& pixels, std::uint32_t& width,
                     std::uint32_t& height, std::uint32_t max_width, std::uint32_t max_height) {
  double scale = 1.0;
  if (max_width > 0 && width > max_width) {
    scale = std::min(scale, static_cast<double>(max_width) / static_cast<double>(width));
  }
  if (max_height > 0 && height > max_height) {
    scale = std::min(scale, static_cast<double>(max_height) / static_cast<double>(height));
  }
  if (scale >= 1.0) {
    return;
  }

  const std::uint32_t dst_w =
      std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(width * scale)));
  const std::uint32_t dst_h =
      std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(height * scale)));
  std::vector<std::uint8_t> resized(static_cast<std::size_t>(dst_w) *
                                    static_cast<std::size_t>(dst_h) * 4U);

  const double ratio_x = static_cast<double>(width) / static_cast<double>(dst_w);
  const double ratio_y = static_cast<double>(height) / static_cast<double>(dst_h);
  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    const double sy = std::clamp((static_cast<double>(dy) + 0.5) * ratio_y - 0.5, 0.0,
                                 static_cast<double>(height - 1U));
    const auto y0 = static_cast<std::uint32_t>(std::floor(sy));
    const std::uint32_t y1 = std::min(y0 + 1U, height - 1U);
    const double fy = sy - static_cast<double>(y0);

    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      const double sx = std::clamp((static_cast<double>(dx) + 0.5) * ratio_x - 0.5, 0.0,
                                   static_cast<double>(width - 1U));
      const auto x0 = static_cast<std::uint32_t>(std::floor(sx));
      const std::uint32_t x1 = std::min(x0 + 1U, width - 1U);
      const double fx = sx - static_cast<double>(x0);

      const std::uint8_t* p00 =
          pixels.data() + (static_cast<std::size_t>(y0) * width + x0) * 4U;
      const std::uint8_t* p10 =
          pixels.data() + (static_cast<std::size_t>(y0) * width + x1) * 4U;
      const std::uint8_t* p01 =
          pixels.data() + (static_cast<std::size_t>(y1) * width + x0) * 4U;
      const std::uint8_t* p11 =
          pixels.data() + (static_cast<std::size_t>(y1) * width + x1) * 4U;

      const double w00 = (1.0 - fx) * (1.0 - fy);
      const double w10 = fx * (1.0 - fy);
      const double w01 = (1.0 - fx) * fy;
      const double w11 = fx * fy;

      std::uint8_t* dst =
          resized.data() + (static_cast<std::size_t>(dy) * dst_w + dx) * 4U;
      for (int c = 0; c < 4; ++c) {
        const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        dst[c] = clamp_u8(static_cast<int>(std::lround(val)));
      }
    }
  }
  pixels = std::move(resized);
  width = dst_w;
  height = dst_h;
}

}  // namespace

core::BufferHandle FFmpegSoftImageDecoder::allocate_buffer(std::size_t bytes) {
  std::lock_guard<std::mutex> lock(pool_mutex_);
  auto& pool = pools_[bytes];
  if (!pool) {
    // 静态图片解码后长期缓存于上层，不需要在解码器内囤积空闲块。
    pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(bytes), 0);
  }
  return pool->acquire();
}

core::Expected<hal::DecodedImage> FFmpegSoftImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }

  FormatGuard fmt_guard;
  const std::string path_str(path);
  if (avformat_open_input(&fmt_guard.ctx, path_str.c_str(), nullptr, nullptr) < 0) {
    return ErrorCode::container_open_failed;
  }
  if (avformat_find_stream_info(fmt_guard.ctx, nullptr) < 0) {
    return ErrorCode::container_read_failed;
  }

  int stream_index = -1;
  for (unsigned i = 0; i < fmt_guard.ctx->nb_streams; ++i) {
    if (fmt_guard.ctx->streams[i] != nullptr && fmt_guard.ctx->streams[i]->codecpar != nullptr &&
        fmt_guard.ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
      stream_index = static_cast<int>(i);
      break;
    }
  }
  if (stream_index < 0) {
    return ErrorCode::unsupported_format;
  }

  AVStream* stream = fmt_guard.ctx->streams[stream_index];
  const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (codec == nullptr) {
    return ErrorCode::unsupported_format;
  }

  CodecGuard codec_guard;
  codec_guard.ctx = avcodec_alloc_context3(codec);
  if (codec_guard.ctx == nullptr) {
    return ErrorCode::decode_failed;
  }
  if (avcodec_parameters_to_context(codec_guard.ctx, stream->codecpar) < 0) {
    return ErrorCode::decode_failed;
  }
  if (avcodec_open2(codec_guard.ctx, codec, nullptr) < 0) {
    return ErrorCode::decode_failed;
  }

  PacketGuard pkt_guard;
  pkt_guard.pkt = av_packet_alloc();
  FrameGuard frame_guard;
  frame_guard.frame = av_frame_alloc();
  if (pkt_guard.pkt == nullptr || frame_guard.frame == nullptr) {
    return ErrorCode::decode_failed;
  }

  bool got_frame = false;
  while (!got_frame && av_read_frame(fmt_guard.ctx, pkt_guard.pkt) >= 0) {
    if (pkt_guard.pkt->stream_index == stream_index) {
      const int send_ret = avcodec_send_packet(codec_guard.ctx, pkt_guard.pkt);
      if (send_ret >= 0) {
        const int recv_ret = avcodec_receive_frame(codec_guard.ctx, frame_guard.frame);
        if (recv_ret == 0) {
          got_frame = true;
        }
      }
    }
    av_packet_unref(pkt_guard.pkt);
  }
  if (!got_frame) {
    // 某些单帧图像解码器（如 PNG/WebP）需要 drain 才吐出首帧。
    if (avcodec_send_packet(codec_guard.ctx, nullptr) >= 0) {
      if (avcodec_receive_frame(codec_guard.ctx, frame_guard.frame) == 0) {
        got_frame = true;
      }
    }
  }
  if (!got_frame) {
    return ErrorCode::decode_failed;
  }

  std::vector<std::uint8_t> bgra;
  if (!convert_frame_to_bgra(frame_guard.frame, bgra)) {
    return ErrorCode::unsupported_format;
  }

  auto width = static_cast<std::uint32_t>(frame_guard.frame->width);
  auto height = static_cast<std::uint32_t>(frame_guard.frame->height);
  const int rotation_cw = resolve_rotation_cw(frame_guard.frame, stream);
  rotate_bgra(bgra, width, height, rotation_cw);
  downsample_bgra(bgra, width, height, options.max_width, options.max_height);

  core::BufferHandle handle = allocate_buffer(bgra.size());
  if (!handle.valid()) {
    return ErrorCode::decode_failed;
  }
  std::memcpy(handle.data(), bgra.data(), bgra.size());

  hal::DecodedImage out;
  out.frame = core::FrameRef(std::move(handle));
  out.width = width;
  out.height = height;
  out.stride = width * 4U;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8};
  return out;
}

}  // namespace mediaflow::ffmpeg
