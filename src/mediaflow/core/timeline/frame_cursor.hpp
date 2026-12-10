// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 流式选帧游标（design: 帧索引策略）。
//
// 用法：Source 节点持有 FrameCursor（可绑定共享 FrameIndex）。
//   loop:
//     result = cursor.select(t', reverse);
//     hit/absent     -> 完成
//     needs_decode   -> 解码下一帧, cursor.push(pts, duration)，重试
//     needs_table    -> 目标区间不可顺序到达（倒放未覆盖 / 回溯），
//                       必须先建表或 seek 到目标之前再推进
// 倒放不允许流式回退：select(reverse=true) 在 t' 未被覆盖时直接返回 needs_table。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "mediaflow/core/timeline/frame_table.hpp"

namespace mediaflow::core {

enum class FrameSelect : std::uint8_t {
  hit = 0,      // 命中；index 在绑定了 FrameIndex 时有效
  absent,       // 确认该时刻无帧
  needs_decode, // 继续解码后续帧
  needs_table,  // 需要索引或 seek：倒放未覆盖 / 目标早于已解码位置
};

struct FrameSelectResult {
  FrameSelect status = FrameSelect::needs_decode;
  std::size_t index = kNoFrame;
};

class FrameCursor {
 public:
  explicit FrameCursor(FrameIndex* index = nullptr) noexcept : index_(index) {}

  // 选择源时刻 source_ts 对应的帧。reverse 为真时要求该时刻已被索引覆盖。
  FrameSelectResult select(std::chrono::nanoseconds source_ts,
                           bool reverse = false) const noexcept;

  // 送入一帧：补全上一帧时长并录制到索引（index_ 可为空，此时只维护当前帧）。
  // duration 传 0 表示未知，由下一帧 push 或 end_of_stream 补全。
  void push(std::chrono::nanoseconds pts,
            std::chrono::nanoseconds duration = std::chrono::nanoseconds::zero());

  // 素材到尾部：补全最后一帧并标记索引完整。
  void end_of_stream(
      std::chrono::nanoseconds last_duration = std::chrono::nanoseconds::zero());

  // seek / epoch 变更：清空当前帧，索引中已录制的部分保留。
  void reset() noexcept { current_.reset(); }

  bool has_current() const noexcept { return current_.has_value(); }
  const std::optional<FrameEntry>& current() const noexcept { return current_; }

 private:
  FrameIndex* index_ = nullptr;
  std::optional<FrameEntry> current_;
};

}  // namespace mediaflow::core
