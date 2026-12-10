// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 关键帧索引：把一轨的关键帧按 PTS 排序，供 scrub 快速定位最近 I 帧。
//
// 构建完成后只读，可被多个解码路径并发查询；查询是对数复杂度，不分配内存。
// 选择规则固定为「目标前最近的关键帧」（at_or_before），避免越过用户落点：
//   - 快速拖动只需要一次 seek，就能跨过任意多个 GOP；
//   - 精确解码从该关键帧继续向前解到目标；
//   - 后退拖动同样取前一个关键帧，不需要反向解码。
//
// 无索引来源（流式/直播）时返回 nullopt，调用方退化为顺序解码。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace mediaflow::core {

struct Keyframe {
  std::chrono::nanoseconds pts{0};
  // 解封装层用于定位的字节偏移；0 表示由调用方自行解析。
  std::uint64_t byte_offset = 0;
};

class KeyframeIndex {
 public:
  void clear() noexcept;
  bool empty() const noexcept;
  std::size_t size() const noexcept;
  const std::vector<Keyframe>& entries() const noexcept { return keyframes_; }

  // 构建期追加：PTS 必须严格递增，否则返回 false 且不修改索引。
  bool add(Keyframe keyframe);

  // 批量构建：按 PTS 排序并去重（相同 PTS 保留首次出现项）。
  void assign(std::vector<Keyframe> keyframes);

  // 目标前最近的关键帧（pts <= target）。目标早于首个关键帧时返回 nullopt。
  std::optional<Keyframe> at_or_before(std::chrono::nanoseconds pts) const;

  // 目标后第一个关键帧（pts > target）。没有更晚的关键帧时返回 nullopt。
  std::optional<Keyframe> first_after(std::chrono::nanoseconds pts) const;

  // 距离目标最近的关键帧；等距时取更早的一项，保证结果确定。
  std::optional<Keyframe> nearest(std::chrono::nanoseconds pts) const;

 private:
  std::vector<Keyframe> keyframes_;
};

}  // namespace mediaflow::core
