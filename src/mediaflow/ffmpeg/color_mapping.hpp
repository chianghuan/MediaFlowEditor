// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 内部色彩枚举映射工具：仅供 src/mediaflow/ffmpeg/*.cpp 使用，禁止被公开头包含。

extern "C" {
#include <libavutil/pixfmt.h>
}

#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::ffmpeg {

inline hal::ColorPrimaries map_av_color_primaries(AVColorPrimaries primaries) noexcept {
  switch (primaries) {
    case AVCOL_PRI_BT709:
      return hal::ColorPrimaries::bt709;
    case AVCOL_PRI_BT470BG:
    case AVCOL_PRI_SMPTE170M:
    case AVCOL_PRI_SMPTE240M:
      return hal::ColorPrimaries::bt601;
    case AVCOL_PRI_SMPTE432:
    case AVCOL_PRI_SMPTE431:
      return hal::ColorPrimaries::display_p3;
    case AVCOL_PRI_BT2020:
      return hal::ColorPrimaries::bt2020;
    default:
      return hal::ColorPrimaries::unspecified;
  }
}

inline hal::TransferFunction map_av_color_transfer(AVColorTransferCharacteristic trc) noexcept {
  switch (trc) {
    case AVCOL_TRC_BT709:
    case AVCOL_TRC_SMPTE170M:
    case AVCOL_TRC_BT2020_10:
    case AVCOL_TRC_BT2020_12:
    case AVCOL_TRC_GAMMA22:
    case AVCOL_TRC_GAMMA28:
      return hal::TransferFunction::sdr;
    case AVCOL_TRC_IEC61966_2_1:
      return hal::TransferFunction::srgb;
    case AVCOL_TRC_LINEAR:
      return hal::TransferFunction::linear;
    case AVCOL_TRC_SMPTE2084:
      return hal::TransferFunction::pq;
    case AVCOL_TRC_ARIB_STD_B67:
      return hal::TransferFunction::hlg;
    default:
      return hal::TransferFunction::unspecified;
  }
}

inline hal::MatrixCoefficients map_av_color_matrix(AVColorSpace space) noexcept {
  switch (space) {
    case AVCOL_SPC_RGB:
      return hal::MatrixCoefficients::identity;
    case AVCOL_SPC_BT709:
      return hal::MatrixCoefficients::bt709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
    case AVCOL_SPC_FCC:
    case AVCOL_SPC_SMPTE240M:
      return hal::MatrixCoefficients::bt601;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
      return hal::MatrixCoefficients::bt2020_ncl;
    default:
      return hal::MatrixCoefficients::unspecified;
  }
}

inline hal::ColorRange map_av_color_range(AVColorRange range, AVPixelFormat pix_fmt) noexcept {
  const bool is_yuvj =
      pix_fmt == AV_PIX_FMT_YUVJ420P || pix_fmt == AV_PIX_FMT_YUVJ422P ||
      pix_fmt == AV_PIX_FMT_YUVJ444P || pix_fmt == AV_PIX_FMT_YUVJ440P;
  if (range == AVCOL_RANGE_JPEG || is_yuvj) {
    return hal::ColorRange::full;
  }
  if (range == AVCOL_RANGE_MPEG) {
    return hal::ColorRange::limited;
  }
  return hal::ColorRange::unspecified;
}

inline hal::BitDepth map_av_bit_depth(AVPixelFormat pix_fmt) noexcept {
  if (pix_fmt == AV_PIX_FMT_YUV420P10LE || pix_fmt == AV_PIX_FMT_P010LE) {
    return hal::BitDepth::bit10;
  }
  if (pix_fmt != AV_PIX_FMT_NONE) {
    return hal::BitDepth::bit8;
  }
  return hal::BitDepth::unknown;
}

inline hal::ColorInfo extract_av_color_info(AVColorPrimaries primaries,
                                            AVColorTransferCharacteristic trc,
                                            AVColorSpace space, AVColorRange range,
                                            AVPixelFormat pix_fmt) noexcept {
  return hal::ColorInfo{
      map_av_color_primaries(primaries),
      map_av_color_transfer(trc),
      map_av_color_matrix(space),
      map_av_color_range(range, pix_fmt),
      map_av_bit_depth(pix_fmt),
  };
}

// 保留 base 中已显式指定的字段，未指定字段由 fallback 补全。
inline hal::ColorInfo merge_unspecified_color(const hal::ColorInfo& base,
                                              const hal::ColorInfo& fallback) noexcept {
  hal::ColorInfo out = base;
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    out.primaries = fallback.primaries;
  }
  if (out.transfer == hal::TransferFunction::unspecified) {
    out.transfer = fallback.transfer;
  }
  if ((out.matrix == hal::MatrixCoefficients::unspecified ||
       out.matrix == hal::MatrixCoefficients::identity) &&
      fallback.matrix != hal::MatrixCoefficients::unspecified &&
      fallback.matrix != hal::MatrixCoefficients::identity) {
    out.matrix = fallback.matrix;
  }
  if (out.range == hal::ColorRange::unspecified) {
    out.range = fallback.range;
  }
  if (out.bit_depth == hal::BitDepth::unknown) {
    out.bit_depth = fallback.bit_depth;
  }
  return out;
}

}  // namespace mediaflow::ffmpeg
