// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 文件级元数据探测：统一覆盖视频、纯音频与静态图片（不依赖上层图）。
// 本头不暴露任何 libav 类型。

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"

namespace mediaflow::ffmpeg {

enum class ProbedMediaKind : std::uint8_t {
  unknown = 0,
  video,
  audio,
  image,
};

struct ProbedVideoStream {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  int rotation_cw = 0;
  bool flip_horizontal = false;
  std::uint32_t sar_num = 1;
  std::uint32_t sar_den = 1;
  std::uint32_t display_width = 0;
  std::uint32_t display_height = 0;
  core::RationalFps fps{0, 1};
  std::string codec_name;
  std::string pixel_format;
  std::uint64_t bitrate_bps = 0;
  bool has_alpha = false;
};

struct ProbedAudioStream {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::string codec_name;
  std::uint64_t bitrate_bps = 0;
  std::chrono::nanoseconds duration{0};
};

struct ProbedFileInfo {
  ProbedMediaKind kind = ProbedMediaKind::unknown;
  std::string container_format;
  std::uint64_t file_size_bytes = 0;
  std::uint64_t bitrate_bps = 0;
  std::chrono::nanoseconds duration{0};
  std::optional<ProbedVideoStream> video;
  std::optional<ProbedAudioStream> audio;
};

core::Expected<ProbedFileInfo> probe_file(std::string_view path);

}  // namespace mediaflow::ffmpeg
