// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/file_probe.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/pixdesc.h>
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

int stream_rotation_cw(const AVStream* stream) noexcept {
  if (stream == nullptr || stream->codecpar == nullptr) {
    return 0;
  }
  const AVPacketSideData* psd = av_packet_side_data_get(
      stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data,
      AV_PKT_DATA_DISPLAYMATRIX);
  if (psd == nullptr || psd->size < static_cast<std::size_t>(9 * sizeof(std::int32_t))) {
    return 0;
  }
  const auto* matrix = reinterpret_cast<const std::int32_t*>(psd->data);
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

bool is_still_image_codec(AVCodecID id) noexcept {
  switch (id) {
    case AV_CODEC_ID_PNG:
    case AV_CODEC_ID_MJPEG:
    case AV_CODEC_ID_WEBP:
    case AV_CODEC_ID_BMP:
    case AV_CODEC_ID_TIFF:
    case AV_CODEC_ID_PPM:
    case AV_CODEC_ID_PGM:
    case AV_CODEC_ID_PBM:
    case AV_CODEC_ID_TARGA:
      return true;
    default:
      return false;
  }
}

bool is_image_demuxer(const char* format_name) noexcept {
  if (format_name == nullptr) {
    return false;
  }
  const std::string_view name(format_name);
  return name.find("image2") != std::string_view::npos ||
         name.find("_pipe") != std::string_view::npos;
}

std::chrono::nanoseconds rescale_duration(std::int64_t duration, AVRational time_base) noexcept {
  if (duration == AV_NOPTS_VALUE || duration <= 0 || time_base.num <= 0 || time_base.den <= 0) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{
      av_rescale_q(duration, time_base, AVRational{1, 1'000'000'000})};
}

}  // namespace

core::Expected<ProbedFileInfo> probe_file(std::string_view path) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }

  FormatGuard guard;
  const std::string path_str(path);
  if (avformat_open_input(&guard.ctx, path_str.c_str(), nullptr, nullptr) < 0) {
    return ErrorCode::container_open_failed;
  }
  if (avformat_find_stream_info(guard.ctx, nullptr) < 0) {
    return ErrorCode::container_read_failed;
  }

  ProbedFileInfo info;
  if (guard.ctx->iformat != nullptr && guard.ctx->iformat->name != nullptr) {
    info.container_format = guard.ctx->iformat->name;
  }
  {
    std::error_code ec;
    const std::uintmax_t sz = std::filesystem::file_size(std::filesystem::path(path_str), ec);
    if (!ec) {
      info.file_size_bytes = static_cast<std::uint64_t>(sz);
    }
  }
  if (guard.ctx->bit_rate > 0) {
    info.bitrate_bps = static_cast<std::uint64_t>(guard.ctx->bit_rate);
  }
  if (guard.ctx->duration != AV_NOPTS_VALUE && guard.ctx->duration > 0) {
    info.duration = std::chrono::nanoseconds{
        av_rescale(guard.ctx->duration, 1'000'000'000, AV_TIME_BASE)};
  }

  const AVStream* primary_video = nullptr;
  const AVStream* primary_audio = nullptr;
  for (unsigned i = 0; i < guard.ctx->nb_streams; ++i) {
    const AVStream* stream = guard.ctx->streams[i];
    if (stream == nullptr || stream->codecpar == nullptr) {
      continue;
    }
    const AVMediaType type = stream->codecpar->codec_type;
    if (type == AVMEDIA_TYPE_VIDEO && primary_video == nullptr) {
      // 音频文件内嵌专辑封面（attached_pic）不视为主视频流。
      if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
        continue;
      }
      primary_video = stream;
    } else if (type == AVMEDIA_TYPE_AUDIO && primary_audio == nullptr) {
      primary_audio = stream;
    }
  }

  if (primary_video == nullptr && primary_audio == nullptr) {
    return ErrorCode::unsupported_format;
  }

  bool detected_image = false;
  if (primary_video != nullptr) {
    const AVCodecParameters* par = primary_video->codecpar;
    ProbedVideoStream v;
    v.width = par->width > 0 ? static_cast<std::uint32_t>(par->width) : 0U;
    v.height = par->height > 0 ? static_cast<std::uint32_t>(par->height) : 0U;
    v.rotation_cw = stream_rotation_cw(primary_video);
    const bool swapped = (v.rotation_cw == 90 || v.rotation_cw == 270);
    v.display_width = swapped ? v.height : v.width;
    v.display_height = swapped ? v.width : v.height;
    if (const char* cname = avcodec_get_name(par->codec_id); cname != nullptr) {
      v.codec_name = cname;
    }
    const auto pix_fmt = static_cast<AVPixelFormat>(par->format);
    if (const char* pname = av_get_pix_fmt_name(pix_fmt); pname != nullptr) {
      v.pixel_format = pname;
    }
    if (const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt); desc != nullptr) {
      v.has_alpha = (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
    }
    if (par->bit_rate > 0) {
      v.bitrate_bps = static_cast<std::uint64_t>(par->bit_rate);
    }

    const bool format_is_image =
        is_image_demuxer(guard.ctx->iformat != nullptr ? guard.ctx->iformat->name : nullptr);
    const bool codec_is_image = is_still_image_codec(par->codec_id);
    if (primary_audio == nullptr &&
        (format_is_image || (codec_is_image && primary_video->nb_frames <= 1))) {
      detected_image = true;
      info.duration = std::chrono::nanoseconds{0};
    } else {
      AVRational rate = primary_video->avg_frame_rate;
      if (rate.num <= 0 || rate.den <= 0) {
        rate = primary_video->r_frame_rate;
      }
      if (rate.num > 0 && rate.den > 0) {
        v.fps = core::RationalFps{static_cast<std::uint32_t>(rate.num),
                                  static_cast<std::uint32_t>(rate.den)};
      }
      if (info.duration.count() <= 0) {
        info.duration = rescale_duration(primary_video->duration, primary_video->time_base);
      }
    }
    info.video = std::move(v);
  }

  if (primary_audio != nullptr) {
    const AVCodecParameters* par = primary_audio->codecpar;
    ProbedAudioStream a;
    a.sample_rate = par->sample_rate > 0 ? static_cast<std::uint32_t>(par->sample_rate) : 0U;
    a.channel_count =
        par->ch_layout.nb_channels > 0 ? static_cast<std::uint32_t>(par->ch_layout.nb_channels) : 0U;
    if (const char* cname = avcodec_get_name(par->codec_id); cname != nullptr) {
      a.codec_name = cname;
    }
    if (par->bit_rate > 0) {
      a.bitrate_bps = static_cast<std::uint64_t>(par->bit_rate);
    }
    a.duration = rescale_duration(primary_audio->duration, primary_audio->time_base);
    if (a.duration.count() <= 0) {
      a.duration = info.duration;
    }
    if (info.duration.count() <= 0) {
      info.duration = a.duration;
    }
    info.audio = std::move(a);
  }

  if (detected_image) {
    info.kind = ProbedMediaKind::image;
  } else if (info.video.has_value()) {
    info.kind = ProbedMediaKind::video;
  } else if (info.audio.has_value()) {
    info.kind = ProbedMediaKind::audio;
  }
  return info;
}

}  // namespace mediaflow::ffmpeg
