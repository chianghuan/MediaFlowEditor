// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "mediaflow/ffmpeg/encoded_packet.hpp"
#include "mediaflow/ffmpeg/parameter_sets.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::ffmpeg {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr AVRational kEncoderTimeBase{1, 1'000'000};

constexpr std::uint32_t kMaxSoftWidth = 7680;
constexpr std::uint32_t kMaxSoftHeight = 4320;
constexpr std::uint32_t kMaxSoftSessions = 16;

inline std::uint8_t clamp_u8(int value) noexcept {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

// 整数定点 RGBA8/BGRA8 -> YUV420P 转换（不依赖 libswscale）：
// 支持 BT.709 / BT.601 与 Limited (TV) / Full (PC) 范围，2x2 块均值下采样色度。
struct RgbToYuvCoeffs {
  int yr, yg, yb, y_offset;
  int ur, ug, ub;
  int vr, vg, vb;
};

RgbToYuvCoeffs select_coeffs(const hal::ColorInfo& color) noexcept {
  const bool full = (color.range == hal::ColorRange::full);
  const bool bt601 = (color.matrix == hal::MatrixCoefficients::bt601);
  // 8-bit 定点缩放系数（乘以 256）。
  if (bt601) {
    if (full) {
      return {77, 150, 29, 0, -43, -85, 128, 128, -107, -21};
    }
    return {66, 129, 25, 16, -38, -74, 112, 112, -94, -18};
  }
  // 默认 BT.709。
  if (full) {
    return {54, 183, 18, 0, -29, -99, 128, 128, -116, -12};
  }
  return {47, 157, 16, 16, -26, -87, 112, 112, -102, -10};
}

void convert_rgb32_to_yuv420p(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                              bool is_rgba, const hal::ColorInfo& color, AVFrame* dst) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;

  const std::size_t src_stride = static_cast<std::size_t>(width) * 4;
  std::uint8_t* y_plane = dst->data[0];
  std::uint8_t* u_plane = dst->data[1];
  std::uint8_t* v_plane = dst->data[2];
  const int y_stride = dst->linesize[0];
  const int u_stride = dst->linesize[1];
  const int v_stride = dst->linesize[2];

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(y_stride);
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* u_row =
        u_plane + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(u_stride);
    std::uint8_t* v_row =
        v_plane + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(v_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4;
      const std::uint8_t* p01 = p00 + 4;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4;
      const std::uint8_t* p11 = p10 + 4;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      u_row[x / 2] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      v_row[x / 2] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

AVColorPrimaries to_av_primaries(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt709:
      return AVCOL_PRI_BT709;
    case hal::ColorPrimaries::bt601:
      return AVCOL_PRI_SMPTE170M;
    case hal::ColorPrimaries::display_p3:
      return AVCOL_PRI_SMPTE432;
    case hal::ColorPrimaries::bt2020:
      return AVCOL_PRI_BT2020;
    case hal::ColorPrimaries::unspecified:
      return AVCOL_PRI_UNSPECIFIED;
  }
  return AVCOL_PRI_UNSPECIFIED;
}

AVColorTransferCharacteristic to_av_transfer(hal::TransferFunction t) noexcept {
  switch (t) {
    case hal::TransferFunction::sdr:
      return AVCOL_TRC_BT709;
    case hal::TransferFunction::srgb:
      return AVCOL_TRC_IEC61966_2_1;
    case hal::TransferFunction::linear:
      return AVCOL_TRC_LINEAR;
    case hal::TransferFunction::pq:
      return AVCOL_TRC_SMPTE2084;
    case hal::TransferFunction::hlg:
      return AVCOL_TRC_ARIB_STD_B67;
    case hal::TransferFunction::unspecified:
      return AVCOL_TRC_UNSPECIFIED;
  }
  return AVCOL_TRC_UNSPECIFIED;
}

AVColorSpace to_av_colorspace(hal::MatrixCoefficients m) noexcept {
  switch (m) {
    case hal::MatrixCoefficients::bt709:
      return AVCOL_SPC_BT709;
    case hal::MatrixCoefficients::bt601:
      return AVCOL_SPC_SMPTE170M;
    case hal::MatrixCoefficients::bt2020_ncl:
      return AVCOL_SPC_BT2020_NCL;
    case hal::MatrixCoefficients::smpte2085:
      return AVCOL_SPC_SMPTE2085;
    case hal::MatrixCoefficients::identity:
      return AVCOL_SPC_RGB;
    case hal::MatrixCoefficients::unspecified:
      return AVCOL_SPC_UNSPECIFIED;
  }
  return AVCOL_SPC_UNSPECIFIED;
}

AVColorRange to_av_range(hal::ColorRange r) noexcept {
  switch (r) {
    case hal::ColorRange::limited:
      return AVCOL_RANGE_MPEG;
    case hal::ColorRange::full:
      return AVCOL_RANGE_JPEG;
    case hal::ColorRange::unspecified:
      return AVCOL_RANGE_UNSPECIFIED;
  }
  return AVCOL_RANGE_UNSPECIFIED;
}

const AVCodec* find_soft_encoder(hal::VideoCodec codec) noexcept {
  switch (codec) {
    case hal::VideoCodec::h264: {
      if (const AVCodec* x264 = avcodec_find_encoder_by_name("libx264"); x264 != nullptr) {
        return x264;
      }
      return avcodec_find_encoder(AV_CODEC_ID_H264);
    }
    case hal::VideoCodec::hevc: {
      if (const AVCodec* x265 = avcodec_find_encoder_by_name("libx265"); x265 != nullptr) {
        return x265;
      }
      return avcodec_find_encoder(AV_CODEC_ID_HEVC);
    }
    case hal::VideoCodec::av1:
      return nullptr;
  }
  return nullptr;
}

int preset_to_crf(hal::VideoQualityPreset preset, hal::VideoCodec codec) noexcept {
  const int offset = (codec == hal::VideoCodec::hevc) ? 2 : 0;
  switch (preset) {
    case hal::VideoQualityPreset::low:
      return 28 + offset;
    case hal::VideoQualityPreset::standard:
      return 23 + offset;
    case hal::VideoQualityPreset::high:
      return 19 + offset;
    case hal::VideoQualityPreset::ultra:
      return 15 + offset;
  }
  return 19 + offset;
}

std::uint64_t estimate_auto_bitrate(const hal::VideoEncoderConfig& config) noexcept {
  double bpp = 0.16;
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      bpp = 0.05;
      break;
    case hal::VideoQualityPreset::standard:
      bpp = 0.10;
      break;
    case hal::VideoQualityPreset::high:
      bpp = 0.18;
      break;
    case hal::VideoQualityPreset::ultra:
      bpp = 0.32;
      break;
  }
  if (config.codec == hal::VideoCodec::hevc) {
    bpp *= 0.65;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const double pixels_per_sec =
      static_cast<double>(config.width) * static_cast<double>(config.height) * fps;
  return std::max<std::uint64_t>(200'000ULL, static_cast<std::uint64_t>(pixels_per_sec * bpp));
}

const char* speed_preset_name(hal::EncoderSpeedPreset preset) noexcept {
  switch (preset) {
    case hal::EncoderSpeedPreset::fast:
      return "veryfast";
    case hal::EncoderSpeedPreset::balanced:
      return "medium";
    case hal::EncoderSpeedPreset::quality:
      return "slow";
  }
  return "medium";
}

const char* profile_option_name(hal::VideoProfile profile, hal::VideoCodec codec) noexcept {
  if (codec == hal::VideoCodec::h264) {
    switch (profile) {
      case hal::VideoProfile::h264_baseline:
        return "baseline";
      case hal::VideoProfile::h264_main:
        return "main";
      case hal::VideoProfile::h264_high:
      case hal::VideoProfile::auto_select:
        return "high";
      default:
        return nullptr;
    }
  }
  if (codec == hal::VideoCodec::hevc) {
    switch (profile) {
      case hal::VideoProfile::hevc_main:
      case hal::VideoProfile::auto_select:
        return "main";
      case hal::VideoProfile::hevc_main10:
        return "main10";
      default:
        return nullptr;
    }
  }
  return nullptr;
}

bool is_annexb_start(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.size() >= 4 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 &&
      bytes[3] == 0x01) {
    return true;
  }
  if (bytes.size() >= 3 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x01) {
    return true;
  }
  return false;
}

}  // namespace

class FFmpegSoftVideoEncoder::Impl {
 public:
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxSoftWidth,
        .max_height = kMaxSoftHeight,
        .max_session_count = kMaxSoftSessions,
        .supports_hdr = false,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1U) != 0U ||
        (config.height & 1U) != 0U || config.fps_numerator == 0 || config.fps_denominator == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxSoftWidth || config.height > kMaxSoftHeight) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit10 ||
        config.input_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }

    const AVCodec* codec = find_soft_encoder(config.codec);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return core::ErrorCode::backend_creation_failed;
    }

    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    context_->pix_fmt = AV_PIX_FMT_YUV420P;
    context_->time_base = kEncoderTimeBase;
    context_->framerate = AVRational{static_cast<int>(config.fps_numerator),
                                     static_cast<int>(config.fps_denominator)};
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (config.closed_gop) {
      context_->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    }
    context_->thread_count = 0;  // 自动按 CPU 核数启用多线程编码

    // 色彩元数据写入码流 VUI，确保播放器与浏览器颜色还原一致。
    hal::ColorInfo color = config.input_color;
    if (color.primaries == hal::ColorPrimaries::unspecified) {
      color.primaries = hal::ColorPrimaries::bt709;
    }
    if (color.transfer == hal::TransferFunction::unspecified) {
      color.transfer = hal::TransferFunction::sdr;
    }
    if (color.matrix == hal::MatrixCoefficients::identity ||
        color.matrix == hal::MatrixCoefficients::unspecified) {
      color.matrix = hal::MatrixCoefficients::bt709;
    }
    if (color.range == hal::ColorRange::unspecified) {
      color.range = hal::ColorRange::limited;
    }
    if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth = hal::BitDepth::bit8;
    }
    effective_color_ = color;

    context_->color_primaries = to_av_primaries(color.primaries);
    context_->color_trc = to_av_transfer(color.transfer);
    context_->colorspace = to_av_colorspace(color.matrix);
    context_->color_range = to_av_range(color.range);

    // GOP 与 B 帧结构。
    const bool all_intra = (config.keyframe_interval.count() == 0);
    if (all_intra) {
      context_->gop_size = 1;
      context_->max_b_frames = 0;
    } else {
      const double fps = static_cast<double>(config.fps_numerator) /
                         static_cast<double>(config.fps_denominator);
      const long long gop = std::llround(
          static_cast<double>(config.keyframe_interval.count()) * fps / 1000.0);
      context_->gop_size = static_cast<int>(std::max<long long>(1, gop));
      if (config.profile == hal::VideoProfile::h264_baseline) {
        context_->max_b_frames = 0;
      } else if (config.max_b_frames >= 0) {
        context_->max_b_frames = config.max_b_frames;
      } else {
        context_->max_b_frames = 2;
      }
    }

    const std::string codec_name = codec->name != nullptr ? codec->name : "";
    const bool is_x264_or_x265 = (codec_name == "libx264" || codec_name == "libx265");
    if (is_x264_or_x265) {
      av_opt_set(context_->priv_data, "preset", speed_preset_name(config.speed_preset), 0);
      if (codec_name == "libx265") {
        av_opt_set(context_->priv_data, "log-level", "error", 0);
      }
      if (const char* prof = profile_option_name(config.profile, config.codec); prof != nullptr) {
        av_opt_set(context_->priv_data, "profile", prof, 0);
      }
    }

    // 码控模式映射：preset_auto / constant_quality / vbr / cbr。
    const hal::VideoRateControlMode mode =
        (config.rate_control == hal::VideoRateControlMode::preset_auto && config.bitrate > 0)
            ? hal::VideoRateControlMode::vbr
            : config.rate_control;

    if (mode == hal::VideoRateControlMode::preset_auto) {
      if (is_x264_or_x265) {
        const int crf = preset_to_crf(config.quality_preset, config.codec);
        av_opt_set(context_->priv_data, "crf", std::to_string(crf).c_str(), 0);
      } else {
        const std::uint64_t target = estimate_auto_bitrate(config);
        context_->bit_rate = static_cast<std::int64_t>(target);
      }
    } else if (mode == hal::VideoRateControlMode::constant_quality) {
      const float clamped_q = std::clamp(config.quality, 0.0F, 1.0F);
      const int base_crf = (config.codec == hal::VideoCodec::hevc) ? 40 : 38;
      const int crf = std::clamp(
          static_cast<int>(std::lround(static_cast<double>(base_crf) - clamped_q * 24.0)), 10, 45);
      if (is_x264_or_x265) {
        av_opt_set(context_->priv_data, "crf", std::to_string(crf).c_str(), 0);
      } else {
        context_->bit_rate = static_cast<std::int64_t>(estimate_auto_bitrate(config));
      }
    } else if (mode == hal::VideoRateControlMode::vbr) {
      const std::uint64_t target =
          config.bitrate > 0 ? config.bitrate : estimate_auto_bitrate(config);
      const std::uint64_t max_br =
          config.max_bitrate > 0 ? std::max(config.max_bitrate, target) : (target * 3 / 2);
      context_->bit_rate = static_cast<std::int64_t>(target);
      context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      context_->rc_buffer_size = static_cast<int>(
          std::min<std::uint64_t>(max_br * 2, static_cast<std::uint64_t>(INT32_MAX)));
    } else if (mode == hal::VideoRateControlMode::cbr) {
      const std::uint64_t target =
          config.bitrate > 0 ? config.bitrate : estimate_auto_bitrate(config);
      context_->bit_rate = static_cast<std::int64_t>(target);
      context_->rc_min_rate = static_cast<std::int64_t>(target);
      context_->rc_max_rate = static_cast<std::int64_t>(target);
      context_->rc_buffer_size = static_cast<int>(
          std::min<std::uint64_t>(target, static_cast<std::uint64_t>(INT32_MAX)));
    }

    if (avcodec_open2(context_, codec, nullptr) < 0) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }

    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }
    frame_->format = AV_PIX_FMT_YUV420P;
    frame_->width = static_cast<int>(config.width);
    frame_->height = static_cast<int>(config.height);
    if (av_frame_get_buffer(frame_, 32) < 0) {
      close();
      return core::ErrorCode::backend_creation_failed;
    }

    // 立即解析 GLOBAL_HEADER 产生的 extradata，使 stream_params() 在开封装器前就绪。
    parameter_sets_.clear();
    if (context_->extradata != nullptr && context_->extradata_size > 0) {
      const VideoCodec ps_codec =
          config.codec == hal::VideoCodec::hevc ? VideoCodec::hevc : VideoCodec::h264;
      const std::span<const std::uint8_t> extradata(
          context_->extradata, static_cast<std::size_t>(context_->extradata_size));
      if (!parameter_sets_.parse_extradata(extradata, ps_codec).ok()) {
        close();
        return core::ErrorCode::backend_creation_failed;
      }
    }

    config_ = config;
    backend_name_ = "ffmpeg-" + codec_name;
    flushed_ = false;
    configured_ = true;
    return {};
  }

  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return core::ErrorCode::invalid_argument;
    }
    if (!frame.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const auto* texture = frame.as<hal::GpuTexture>();
    if (texture == nullptr || texture->native_texture == nullptr ||
        texture->kind != hal::TextureKind::cpu_buffer) {
      return core::ErrorCode::invalid_argument;
    }
    if (texture->format != hal::PixelFormat::bgra8 && texture->format != hal::PixelFormat::rgba8) {
      return core::ErrorCode::unsupported_format;
    }
    if (texture->width != config_.width || texture->height != config_.height) {
      return core::ErrorCode::invalid_argument;
    }

    if (av_frame_make_writable(frame_) < 0) {
      return core::ErrorCode::encode_failed;
    }
    const bool is_rgba = (texture->format == hal::PixelFormat::rgba8);
    convert_rgb32_to_yuv420p(static_cast<const std::uint8_t*>(texture->native_texture),
                             config_.width, config_.height, is_rgba, effective_color_, frame_);

    frame_->pts = av_rescale_q(pts.count(), kNanosecondsTimeBase, context_->time_base);
    frame_->color_primaries = context_->color_primaries;
    frame_->color_trc = context_->color_trc;
    frame_->colorspace = context_->colorspace;
    frame_->color_range = context_->color_range;

    const int sent = avcodec_send_frame(context_, frame_);
    if (sent == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (sent < 0) {
      return core::ErrorCode::encode_failed;
    }
    return {};
  }

  core::Expected<hal::EncodedPacket> retrieve_packet_sync() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    av_packet_unref(packet_);
    const int received = avcodec_receive_packet(context_, packet_);
    if (received == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (received == AVERROR_EOF) {
      return core::ErrorCode::container_eof;
    }
    if (received < 0) {
      return core::ErrorCode::encode_failed;
    }

    core::Expected<EncodedPacket> adopted = adopt_native_packet(packet_);
    if (!adopted) {
      return adopted.error();
    }
    EncodedPacket out = std::move(adopted).value();
    const std::int64_t pts_ticks =
        (packet_->pts != AV_NOPTS_VALUE) ? packet_->pts : packet_->dts;
    const std::int64_t dts_ticks =
        (packet_->dts != AV_NOPTS_VALUE) ? packet_->dts : pts_ticks;
    out.pts = std::chrono::nanoseconds{
        av_rescale_q(pts_ticks, context_->time_base, kNanosecondsTimeBase)};
    out.dts = std::chrono::nanoseconds{
        av_rescale_q(dts_ticks, context_->time_base, kNanosecondsTimeBase)};
    out.kind = StreamKind::video;
    out.stream_index = 0;
    out.is_key_frame = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
    out.bitstream_format =
        is_annexb_start(out.data) ? BitstreamFormat::annexb : BitstreamFormat::avcc;
    return out;
  }

  core::Status flush() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    const int sent = avcodec_send_frame(context_, nullptr);
    if (sent < 0 && sent != AVERROR_EOF) {
      return core::ErrorCode::encode_failed;
    }
    flushed_ = true;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept {
    if (!configured_ || config_.fps_numerator == 0) {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t frame_ns =
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator);
    const std::int64_t delay_frames =
        (context_ != nullptr && context_->max_b_frames > 0) ? (context_->max_b_frames + 2) : 1;
    return std::chrono::nanoseconds{frame_ns * delay_frames};
  }

  hal::VideoStreamParams stream_params() const {
    hal::VideoStreamParams params;
    if (!configured_) {
      return params;
    }
    params.codec = config_.codec;
    params.width = config_.width;
    params.height = config_.height;
    params.frame_duration = std::chrono::nanoseconds{
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator)};
    params.parameter_sets = parameter_sets_.sets();
    params.color = effective_color_;
    return params;
  }

  std::string backend_name() const { return backend_name_; }

 private:
  void close() noexcept {
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    parameter_sets_.clear();
    backend_name_.clear();
    flushed_ = false;
    configured_ = false;
  }

  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  ParameterSetStore parameter_sets_;
  hal::VideoEncoderConfig config_;
  hal::ColorInfo effective_color_;
  std::string backend_name_;
  bool flushed_ = false;
  bool configured_ = false;
};

FFmpegSoftVideoEncoder::FFmpegSoftVideoEncoder() : impl_(std::make_unique<Impl>()) {}

FFmpegSoftVideoEncoder::~FFmpegSoftVideoEncoder() = default;

hal::VideoEncoderCapabilities FFmpegSoftVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status FFmpegSoftVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                  std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Task<core::Expected<hal::EncodedPacket>> FFmpegSoftVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status FFmpegSoftVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegSoftVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams FFmpegSoftVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string FFmpegSoftVideoEncoder::backend_name() const { return impl_->backend_name(); }

}  // namespace mediaflow::ffmpeg
