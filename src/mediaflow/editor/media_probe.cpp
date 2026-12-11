// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/media_probe.hpp"

#include <utility>

#include "mediaflow/ffmpeg/file_probe.hpp"

namespace mediaflow::editor {

using core::Expected;

Expected<MediaProbe> probe_media(std::string_view path) {
  Expected<ffmpeg::ProbedFileInfo> probed = ffmpeg::probe_file(path);
  if (!probed) {
    return probed.error();
  }

  const ffmpeg::ProbedFileInfo& src = probed.value();
  MediaProbe out;
  switch (src.kind) {
    case ffmpeg::ProbedMediaKind::video:
      out.kind = MediaKind::video;
      break;
    case ffmpeg::ProbedMediaKind::audio:
      out.kind = MediaKind::audio;
      break;
    case ffmpeg::ProbedMediaKind::image:
      out.kind = MediaKind::image;
      break;
    default:
      out.kind = MediaKind::unknown;
      break;
  }
  out.container_format = src.container_format;
  out.file_size_bytes = src.file_size_bytes;
  out.bitrate_bps = src.bitrate_bps;
  out.duration = src.duration;

  if (src.video.has_value()) {
    VideoStreamProbe v;
    v.width = src.video->width;
    v.height = src.video->height;
    v.rotation_cw = src.video->rotation_cw;
    v.flip_horizontal = src.video->flip_horizontal;
    v.sar_num = src.video->sar_num;
    v.sar_den = src.video->sar_den;
    v.display_width = src.video->display_width;
    v.display_height = src.video->display_height;
    v.fps = src.video->fps;
    v.codec_name = src.video->codec_name;
    v.pixel_format = src.video->pixel_format;
    v.bitrate_bps = src.video->bitrate_bps;
    v.has_alpha = src.video->has_alpha;
    out.width = v.display_width;
    out.height = v.display_height;
    out.video = std::move(v);
  }
  if (src.audio.has_value()) {
    AudioStreamProbe a;
    a.sample_rate = src.audio->sample_rate;
    a.channel_count = src.audio->channel_count;
    a.codec_name = src.audio->codec_name;
    a.bitrate_bps = src.audio->bitrate_bps;
    a.duration = src.audio->duration;
    out.audio = std::move(a);
  }
  return out;
}

}  // namespace mediaflow::editor
