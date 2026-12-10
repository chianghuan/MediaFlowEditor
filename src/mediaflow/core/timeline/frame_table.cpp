// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/timeline/frame_table.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {

namespace {

using ClockDuration = std::chrono::nanoseconds;

}  // namespace

Expected<FrameIndex> FrameIndex::from_entries(std::vector<FrameEntry> entries, bool complete) {
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (entries[i].duration <= ClockDuration::zero()) {
      return Expected<FrameIndex>(ErrorCode::invalid_argument);
    }
    if (i > 0 && entries[i].pts <= entries[i - 1].pts) {
      return Expected<FrameIndex>(ErrorCode::invalid_argument);
    }
  }

  FrameIndex index;
  index.entries_ = std::move(entries);
  if (!index.entries_.empty()) {
    // 从首帧起点到末帧终点视为一段：段内的 VFR 空隙是「确认无帧」，不是「未录制」。
    const FrameEntry& last = index.entries_.back();
    index.add_interval(index.entries_.front().pts, last.pts + last.duration);
  }
  index.complete_ = complete;
  return Expected<FrameIndex>(std::move(index));
}

void FrameIndex::append(ClockDuration pts, ClockDuration duration) {
  if (complete_) return;
  if (duration < ClockDuration::zero()) duration = ClockDuration::zero();

  if (!entries_.empty()) {
    if (pts <= entries_.back().pts) return;  // 重复/回退帧
    if (pending_duration_) {
      entries_.back().duration = pts - entries_.back().pts;
      add_interval(entries_.back().pts, pts);
      pending_duration_ = false;
    }
  }

  entries_.push_back(FrameEntry{pts, duration});
  if (duration > ClockDuration::zero()) {
    add_interval(pts, pts + duration);
  } else {
    pending_duration_ = true;
  }
}

void FrameIndex::mark_complete(ClockDuration last_duration) {
  if (pending_duration_ && !entries_.empty() && last_duration > ClockDuration::zero()) {
    entries_.back().duration = last_duration;
    add_interval(entries_.back().pts, entries_.back().pts + last_duration);
    pending_duration_ = false;
  }
  complete_ = true;
}

FrameLookupResult FrameIndex::lookup(ClockDuration source_ts) const noexcept {
  const FrameRange* range = find_range(source_ts);
  if (range == nullptr) {
    // 完整索引之外确认无帧；未完整索引之外属于未录制。
    return complete_ ? FrameLookupResult{FrameLookup::absent, kNoFrame}
                     : FrameLookupResult{FrameLookup::unknown, kNoFrame};
  }

  const std::size_t index = select_frame(entries_, source_ts);
  if (index == kNoFrame) return FrameLookupResult{FrameLookup::absent, kNoFrame};
  // 防止借用相邻覆盖段之前的帧。
  if (entries_[index].pts < range->begin) return FrameLookupResult{FrameLookup::absent, kNoFrame};
  return FrameLookupResult{FrameLookup::hit, index};
}

bool FrameIndex::covers(ClockDuration source_ts) const noexcept {
  return complete_ || find_range(source_ts) != nullptr;
}

bool FrameIndex::covers_span(ClockDuration begin, ClockDuration end) const noexcept {
  if (complete_ || begin >= end) return covers(begin);

  ClockDuration cursor = begin;
  while (cursor < end) {
    const FrameRange* range = find_range(cursor);
    if (range == nullptr) return false;
    cursor = range->end;
  }
  return true;
}

void FrameIndex::add_interval(ClockDuration begin, ClockDuration end) {
  if (end <= begin) return;

  if (!coverage_.empty() && begin <= coverage_.back().end) {
    if (end > coverage_.back().end) coverage_.back().end = end;
    return;
  }
  coverage_.push_back(FrameRange{begin, end});
}

const FrameRange* FrameIndex::find_range(ClockDuration source_ts) const noexcept {
  const auto it = std::upper_bound(coverage_.begin(), coverage_.end(), source_ts,
                                   [](ClockDuration value, const FrameRange& range) {
                                     return value < range.begin;
                                   });
  if (it == coverage_.begin()) return nullptr;

  const FrameRange& candidate = *(it - 1);
  return source_ts < candidate.end ? &candidate : nullptr;
}

}  // namespace mediaflow::core
