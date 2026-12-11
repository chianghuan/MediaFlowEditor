// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 素材探测工具（对外提供）：
//
// 统一支持视频、纯音频与静态图片文件的结构化元数据探测，不建图、不播放。
// 保留顶层 width / height / duration 字段以完全向后兼容既有调用方。

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"

namespace mediaflow::editor {

enum class MediaKind : std::uint8_t {
  unknown = 0,
  video,
  audio,
  image,
};

struct VideoStreamProbe {
  std::uint32_t width = 0;           // 原始编码宽
  std::uint32_t height = 0;          // 原始编码高
  int rotation_cw = 0;               // 顺时针展示旋转角（0 / 90 / 180 / 270）
  bool flip_horizontal = false;      // 旋转前是否水平镜像翻转（DisplayMatrix det < 0）
  std::uint32_t sar_num = 1;         // 像素宽高比分子（1:1 表示方形像素）
  std::uint32_t sar_den = 1;         // 像素宽高比分母
  std::uint32_t display_width = 0;   // SAR 还原并旋转后的展示宽
  std::uint32_t display_height = 0;  // SAR 还原并旋转后的展示高
  core::RationalFps fps{0, 1};       // 视频帧率（静态图或未知时 num == 0）
  std::string codec_name;
  std::string pixel_format;
  std::uint64_t bitrate_bps = 0;
  bool has_alpha = false;
};

struct AudioStreamProbe {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::string codec_name;
  std::uint64_t bitrate_bps = 0;
  std::chrono::nanoseconds duration{0};
};

struct MediaProbe {
  MediaKind kind = MediaKind::unknown;
  std::string container_format;
  std::uint64_t file_size_bytes = 0;
  std::uint64_t bitrate_bps = 0;

  // 顶层便捷字段：旋转后的展示宽高与总时长（纯音频宽高为 0；静态图片时长为 0）。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::chrono::nanoseconds duration{0};

  std::optional<VideoStreamProbe> video;
  std::optional<AudioStreamProbe> audio;

  bool has_video() const noexcept { return video.has_value(); }
  bool has_audio() const noexcept { return audio.has_value(); }
};

// 探测媒体文件（视频 / 音频 / 静态图片）的结构化元数据。
core::Expected<MediaProbe> probe_media(std::string_view path);

}  // namespace mediaflow::editor
