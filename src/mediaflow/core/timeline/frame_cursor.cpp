// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/timeline/frame_cursor.hpp"

namespace mediaflow::core {

FrameSelectResult FrameCursor::select(std::chrono::nanoseconds source_ts,
                                      bool reverse) const noexcept {
  // 倒放不能靠「向前解码直到超过 t'」推进，必须有已覆盖的索引。
  if (reverse && (index_ == nullptr || !index_->covers(source_ts))) {
    return FrameSelectResult{FrameSelect::needs_table, kNoFrame};
  }

  if (index_ != nullptr) {
    const FrameLookupResult lookup = index_->lookup(source_ts);
    if (lookup.status == FrameLookup::hit) {
      return FrameSelectResult{FrameSelect::hit, lookup.index};
    }
    if (lookup.status == FrameLookup::absent) {
      return FrameSelectResult{FrameSelect::absent, kNoFrame};
    }
  }

  if (current_.has_value()) {
    const FrameEntry& frame = *current_;
    if (source_ts < frame.pts) {
      // 目标早于已解码位置：顺序推进无法到达。
      return FrameSelectResult{FrameSelect::needs_table, kNoFrame};
    }
    if (frame.duration > std::chrono::nanoseconds::zero()) {
      if (source_ts < frame.pts + frame.duration) {
        return FrameSelectResult{FrameSelect::hit, kNoFrame};
      }
      return FrameSelectResult{FrameSelect::needs_decode, kNoFrame};
    }
    // 时长未知：只确认帧起点，之后的时刻需要下一帧来判定。
    return source_ts == frame.pts ? FrameSelectResult{FrameSelect::hit, kNoFrame}
                                  : FrameSelectResult{FrameSelect::needs_decode, kNoFrame};
  }

  return FrameSelectResult{FrameSelect::needs_decode, kNoFrame};
}

void FrameCursor::push(std::chrono::nanoseconds pts, std::chrono::nanoseconds duration) {
  if (index_ != nullptr) index_->append(pts, duration);
  current_ = FrameEntry{pts, duration};
}

void FrameCursor::end_of_stream(std::chrono::nanoseconds last_duration) {
  if (index_ != nullptr) index_->mark_complete(last_duration);
  if (current_.has_value() && current_->duration <= std::chrono::nanoseconds::zero() &&
      last_duration > std::chrono::nanoseconds::zero()) {
    current_->duration = last_duration;
  }
}

}  // namespace mediaflow::core
