// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 帧选择与帧索引（design: 帧选择与可变帧率 / 帧索引策略）。
//
// 规则：
// 1. 选择规则：pts <= t < pts + duration，下闭开；VFR 素材按自身 pts 表驱动。
// 2. 查询三态：hit / absent / unknown。absent 是「确认无帧」（VFR 空隙、表尾之后），
//    unknown 是「该区间尚未录制」——两者不可混同。
// 3. 建表分两路：容器能低成本给出索引时一次性导入；否则流式推进并在过程中录表，
//    覆盖区间按段累积，seek 跳段不回填未解码区间。
// 4. 倒放要求目标区间已被覆盖（见 FrameCursor::select）。
// 5. 本层只做选择与索引，不解释 trim / speed —— 输入应已由 warp() 换算成源时刻。
// 6. 帧时间索引与容器 seek 索引不同：本索引是逐帧 pts + duration，只用于选帧；
//    关键帧索引（含字节偏移）属于 demux 层，跳转/倒放先按其定位解码起点，再向前解码。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "mediaflow/core/error.hpp"

namespace mediaflow::core {

struct FrameEntry {
  std::chrono::nanoseconds pts{0};
  std::chrono::nanoseconds duration{0};
};

inline constexpr std::size_t kNoFrame = static_cast<std::size_t>(-1);

// 二分查找满足 pts <= source_ts < pts + duration 的帧下标；无匹配返回 kNoFrame。
// 精确边界：source_ts 恰好等于某帧 pts 时选中该帧，不选中前一帧。
// frames 必须按 pts 严格升序。
inline std::size_t select_frame(std::span<const FrameEntry> frames,
                                std::chrono::nanoseconds source_ts) noexcept {
  std::size_t low = 0;
  std::size_t high = frames.size();
  while (low < high) {
    const std::size_t mid = low + (high - low) / 2;
    if (frames[mid].pts <= source_ts) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }

  if (low == 0) return kNoFrame;

  const FrameEntry& entry = frames[low - 1];
  if (entry.duration <= std::chrono::nanoseconds::zero()) return kNoFrame;
  return source_ts < entry.pts + entry.duration ? low - 1 : kNoFrame;
}

enum class FrameLookup : std::uint8_t {
  hit = 0,   // 命中，index 有效
  absent,    // 已覆盖且确认该时刻无帧
  unknown,   // 该时刻尚未录制，需继续解码或先建表
};

struct FrameLookupResult {
  FrameLookup status = FrameLookup::unknown;
  std::size_t index = kNoFrame;
};

// 一段已录制的源时间区间 [begin, end)。段内的 VFR 空隙是「确认无帧」。
struct FrameRange {
  std::chrono::nanoseconds begin{0};
  std::chrono::nanoseconds end{0};
};

// 帧索引：持有已录帧表与覆盖区间，可整体导入或流式追加。
class FrameIndex {
 public:
  // 一次性导入（快速 demux 路径）。entries 必须按 pts 严格升序且 duration > 0，
  // 否则返回 invalid_argument。complete 表示该表已覆盖整个素材。
  static Expected<FrameIndex> from_entries(std::vector<FrameEntry> entries, bool complete);

  // 流式追加。duration 传 0 表示未知，等下一帧到达时由 append 自动补全为 pts 差。
  // pts 不大于已录最后一帧时视为重复/回退帧，直接忽略（seek 回放不破坏索引）。
  void append(std::chrono::nanoseconds pts, std::chrono::nanoseconds duration);

  // 素材 EOF：补全最后一帧（给定 duration 时）并标记索引完整。
  void mark_complete(std::chrono::nanoseconds last_duration = std::chrono::nanoseconds::zero());

  FrameLookupResult lookup(std::chrono::nanoseconds source_ts) const noexcept;

  // t 是否可判定（落在某个覆盖段内，或索引已完整）。
  bool covers(std::chrono::nanoseconds source_ts) const noexcept;

  // [begin, end) 是否全部可判定。
  bool covers_span(std::chrono::nanoseconds begin, std::chrono::nanoseconds end) const noexcept;

  bool complete() const noexcept { return complete_; }
  const std::vector<FrameEntry>& entries() const noexcept { return entries_; }
  const std::vector<FrameRange>& coverage() const noexcept { return coverage_; }

 private:
  void add_interval(std::chrono::nanoseconds begin, std::chrono::nanoseconds end);
  const FrameRange* find_range(std::chrono::nanoseconds source_ts) const noexcept;

  std::vector<FrameEntry> entries_;
  std::vector<FrameRange> coverage_;
  bool complete_ = false;
  bool pending_duration_ = false;  // 最后一帧 duration 待补
};

}  // namespace mediaflow::core
