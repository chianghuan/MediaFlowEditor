// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/display_orientation.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <optional>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/frame.h>
}

namespace mediaflow::ffmpeg {
namespace {

std::optional<int> parse_rotate_metadata(const AVStream* stream) noexcept {
  if (stream == nullptr || stream->metadata == nullptr) {
    return std::nullopt;
  }
  const AVDictionaryEntry* tag = av_dict_get(stream->metadata, "rotate", nullptr, 0);
  if (tag == nullptr || tag->value == nullptr || tag->value[0] == '\0') {
    return std::nullopt;
  }
  char* end = nullptr;
  const double degrees = std::strtod(tag->value, &end);
  if (end == tag->value || !std::isfinite(degrees)) {
    return std::nullopt;
  }
  // 老式 stream->metadata["rotate"] 直接存储顺时针角度（如 "90" / "270" / "-90"）。
  return normalize_rotation_cw(degrees);
}

}  // namespace

int normalize_rotation_cw(double degrees) noexcept {
  if (!std::isfinite(degrees)) {
    return 0;
  }
  const int rounded = static_cast<int>(std::llround(degrees));
  const int norm = ((rounded % 360) + 360) % 360;
  if (norm >= 45 && norm < 135) return 90;
  if (norm >= 135 && norm < 225) return 180;
  if (norm >= 225 && norm < 315) return 270;
  return 0;
}

DisplayOrientation parse_display_matrix(const std::int32_t matrix[9]) noexcept {
  if (matrix == nullptr) {
    return {};
  }
  const double a = static_cast<double>(matrix[0]);
  const double b = static_cast<double>(matrix[1]);
  const double c = static_cast<double>(matrix[3]);
  const double d = static_cast<double>(matrix[4]);
  const double det = a * d - b * c;
  if (det == 0.0 || !std::isfinite(det)) {
    return {};
  }

  std::int32_t work[9];
  std::memcpy(work, matrix, sizeof(work));

  DisplayOrientation out;
  if (det < 0.0) {
    // 行向量右乘约定 (p, q, 1) * M：
    // 先水平翻转 (p -> -p) 再旋转等价于 M = H * R，其中 H = diag(-1, 1, 1) 把第 0 行取反。
    // 左乘 H（把第 0 行取反）即可还原出 det > 0 的纯旋转矩阵 R。
    out.flip_horizontal = true;
    work[0] = static_cast<std::int32_t>(-static_cast<std::int64_t>(work[0]));
    work[1] = static_cast<std::int32_t>(-static_cast<std::int64_t>(work[1]));
  }

  // av_display_rotation_get 返回逆时针（CCW）角度，取反得到顺时针（CW）角度。
  const double ccw = av_display_rotation_get(work);
  if (!std::isfinite(ccw)) {
    return {};
  }
  out.rotation_cw = normalize_rotation_cw(-ccw);
  return out;
}

DisplayOrientation resolve_stream_orientation(const AVStream* stream) noexcept {
  if (stream == nullptr) {
    return {};
  }
  if (stream->codecpar != nullptr) {
    const AVPacketSideData* psd = av_packet_side_data_get(
        stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX);
    if (psd != nullptr && psd->size >= static_cast<std::size_t>(9 * sizeof(std::int32_t))) {
      return parse_display_matrix(reinterpret_cast<const std::int32_t*>(psd->data));
    }
  }
  if (const std::optional<int> legacy_cw = parse_rotate_metadata(stream); legacy_cw.has_value()) {
    return DisplayOrientation{*legacy_cw, false};
  }
  return {};
}

DisplayOrientation resolve_frame_orientation(const AVFrame* frame,
                                             const AVStream* stream) noexcept {
  if (frame != nullptr) {
    if (const AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
        sd != nullptr && sd->size >= static_cast<std::size_t>(9 * sizeof(std::int32_t))) {
      return parse_display_matrix(reinterpret_cast<const std::int32_t*>(sd->data));
    }
  }
  return resolve_stream_orientation(stream);
}

std::pair<std::uint32_t, std::uint32_t> resolve_stream_sar(AVFormatContext* format_ctx,
                                                           AVStream* stream) noexcept {
  if (stream == nullptr) {
    return {1U, 1U};
  }
  AVRational sar = av_guess_sample_aspect_ratio(format_ctx, stream, nullptr);
  if (sar.num <= 0 || sar.den <= 0) {
    return {1U, 1U};
  }
  const auto num = static_cast<std::uint32_t>(sar.num);
  const auto den = static_cast<std::uint32_t>(sar.den);
  const std::uint32_t g = std::gcd(num, den);
  return {num / g, den / g};
}

DisplayGeometry compute_display_geometry(std::uint32_t coded_width, std::uint32_t coded_height,
                                         std::uint32_t sar_num, std::uint32_t sar_den,
                                         DisplayOrientation orientation) noexcept {
  DisplayGeometry geo;
  geo.orientation = orientation;
  if (coded_width == 0 || coded_height == 0) {
    return geo;
  }

  std::uint32_t square_w = coded_width;
  std::uint32_t square_h = coded_height;
  if (sar_num > 0 && sar_den > 0 && sar_num != sar_den) {
    const std::uint32_t g = std::gcd(sar_num, sar_den);
    geo.sar_num = sar_num / g;
    geo.sar_den = sar_den / g;
    if (geo.sar_num > geo.sar_den) {
      geo.sar_scale_x = static_cast<double>(geo.sar_num) / static_cast<double>(geo.sar_den);
      square_w = std::max<std::uint32_t>(
          1U, static_cast<std::uint32_t>(
                  std::llround(static_cast<double>(coded_width) * geo.sar_scale_x)));
    } else {
      geo.sar_scale_y = static_cast<double>(geo.sar_den) / static_cast<double>(geo.sar_num);
      square_h = std::max<std::uint32_t>(
          1U, static_cast<std::uint32_t>(
                  std::llround(static_cast<double>(coded_height) * geo.sar_scale_y)));
    }
  }

  const bool swapped = orientation.swaps_dimensions();
  geo.display_width = swapped ? square_h : square_w;
  geo.display_height = swapped ? square_w : square_h;
  return geo;
}

}  // namespace mediaflow::ffmpeg
