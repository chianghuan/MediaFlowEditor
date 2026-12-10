// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/media_probe.hpp"

#include <string>

#include "mediaflow/ffmpeg/multi_stream_reader.hpp"

namespace mediaflow::editor {

using core::ErrorCode;
using core::Expected;

Expected<MediaProbe> probe_media(std::string_view path) {
  ffmpeg::MultiStreamReader reader;
  Expected<ffmpeg::ContainerInfo> opened = reader.open(std::string(path));
  if (!opened) {
    return opened.error();
  }

  const ffmpeg::ContainerInfo& container = opened.value();
  if (!container.video_stream_index.has_value()) {
    return ErrorCode::unsupported_format;
  }
  for (const ffmpeg::StreamInfo& stream : container.streams) {
    if (stream.kind != ffmpeg::StreamKind::video ||
        stream.stream_index != container.video_stream_index.value()) {
      continue;
    }
    MediaProbe probe;
    probe.width = stream.video.width;
    probe.height = stream.video.height;
    probe.duration = container.duration;
    return probe;
  }
  return ErrorCode::unsupported_format;
}

}  // namespace mediaflow::editor
