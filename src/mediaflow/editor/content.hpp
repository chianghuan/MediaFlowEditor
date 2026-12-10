// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 素材表与播放内容快照（design D1/D3）。
//
// 素材表只保存调度所需的平台路径：容器尺寸、编码与参数集由各轨道的读取源
// 在装配解码链时探测并自持，避免在加载期重复打开文件。

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::editor {

struct SourceEntry {
  std::string path;
};

using SourceTable = std::unordered_map<core::SourceId, SourceEntry>;

enum class TrackKind : std::uint8_t { video, audio };
using TrackKindTable = std::unordered_map<core::TrackId, TrackKind>;

// 播放器所需的全部内容，创建/重建时整份拷贝，运行期只读。
struct PlayerContent {
  core::Timeline timeline;
  SourceTable sources;
  TrackKindTable track_kinds;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::chrono::nanoseconds duration{0};

  // 未标注类型的程序化内容按既有纯视频语义处理。
  TrackKind track_kind(core::TrackId track) const noexcept {
    const auto found = track_kinds.find(track);
    return found == track_kinds.end() ? TrackKind::video : found->second;
  }

  core::Timeline video_timeline() const {
    core::Timeline result;
    for (const core::Clip& clip : timeline.clips()) {
      if (track_kind(clip.track) == TrackKind::video) {
        static_cast<void>(result.add_clip(clip));
      }
    }
    return result;
  }

  // 音频时间线：包含显式音频轨片段，以及所有音量 > 0 的视频轨片段（伴随视频一起变速/倒放）。
  core::Timeline audio_timeline() const {
    core::Timeline result;
    for (const core::Clip& clip : timeline.clips()) {
      if (clip.offline || clip.volume <= 0.0F) {
        continue;
      }
      const TrackKind kind = track_kind(clip.track);
      if (kind == TrackKind::audio || kind == TrackKind::video) {
        static_cast<void>(result.add_clip(clip));
      }
    }
    return result;
  }

  bool has_audio_tracks() const noexcept {
    for (const core::Clip& clip : timeline.clips()) {
      if (!clip.offline && clip.volume > 0.0F) {
        return true;
      }
    }
    return false;
  }
};

}  // namespace mediaflow::editor
