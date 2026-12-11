// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 解码产物重排缓冲（design: B 帧重排与呈现顺序 / D14 按时间索引）。
//
// 契约：
//  - 解码器按呈现顺序（pts）产出帧，与本项目使用的 FFmpeg/平台解码器一致；
//    因此本层不做重排深度猜测，也不引入固定窗口；
//  - 缓冲按 pts 有序保存产物，并按目标时刻取「不晚于 target 的最近一帧」，
//    正放与倒放的选择规则相同（pts <= target < pts + duration）；
//  - 只有已解出的最大 pts 越过 target（或流结束）才允许释放，避免目标帧尚未到达；
//  - 正放释放 target 之前的帧；倒放释放 target 之后的帧（低处帧留给后续更早的目标）；
//  - hold 时保留选中的当前帧：变速 < 1 或重复目标会多次请求同一帧，不能取走即删；
//  - flush/seek 时整体清空。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <vector>

#include "mediaflow/hal/video_decoder.hpp"

namespace mediaflow::pipeline {

class FrameReorderBuffer {
 public:
  // 消费方向：决定释放目标帧哪一侧的缓冲。
  enum class Direction : std::uint8_t {
    forward = 0,
    reverse = 1,
  };

  // 缓存内存与帧数上限：防止长 GOP 倒放把数百帧未压缩像素全部囤在内存导致 OOM。
  // 任一维度为 0 表示不限制该维度；淘汰时至少保留 2 帧（候选帧 + 安全点帧）保证前进。
  struct Budget {
    std::size_t max_frames = 60;
    std::size_t max_bytes = 128U * 1024U * 1024U;
  };

  FrameReorderBuffer() noexcept = default;
  explicit FrameReorderBuffer(Budget budget) noexcept : budget_(budget) {}

  void set_budget(Budget budget) noexcept {
    budget_ = budget;
    enforce_budget();
  }
  Budget budget() const noexcept { return budget_; }

  // 按 pts 有序插入；相同 pts 只保留先到的帧，保证结果确定。
  // 超出预算时优先淘汰头部（pts 最小）的旧帧，并记录被淘汰帧的最大 pts。
  void push(hal::DecodedFrame frame);

  // 正放追帧早丢：只保留 pts <= target 中最大的那 1 帧（及 > target 的帧），
  // 立即释放更早的废帧归还帧池，使正放长 GOP Seek 内存恒定为 1~2 帧。
  void prune_forward(std::chrono::nanoseconds target) noexcept;

  // 标记流结束：此后不再等待更晚的帧，剩余帧可全部按呈现顺序释放。
  void mark_end() noexcept { end_of_stream_ = true; }

  // 取 target 时刻应呈现的帧（pts <= target + tolerance 中最大者）。
  // tolerance 只放宽候选帧的选取，不参与安全点判断：时间线时刻与容器 pts 的
  // 取整方式不同（floor vs 最近）时可能差 1ns，恰好落在帧边界前。
  // 返回 nullopt 表示安全点尚未到达，或缓冲中没有不晚于 target + tolerance 的帧。
  // hold=true 时选中帧保留在缓冲中，重复目标仍能取到同一帧。
  // allow_held 仅在「安全点已到、缓冲里全是不晚于目标之后」时允许退回保留帧：
  // 调用方用有限的探测预算确认目标帧确实不会再来后置位（低源帧率/坏流）。
  std::optional<hal::DecodedFrame> take_for(std::chrono::nanoseconds target,
                                            std::chrono::nanoseconds tolerance = {},
                                            Direction direction = Direction::forward,
                                            bool hold = false, bool allow_held = false);

  // seek / 不连续 / 代次切换：整体清空，不残留跨段状态。
  void clear() noexcept {
    frames_.clear();
    held_.reset();
    cached_bytes_ = 0;
    evicted_max_pts_.reset();
    end_of_stream_ = false;
  }

  bool empty() const noexcept { return frames_.empty() && !held_.has_value(); }
  std::size_t size() const noexcept { return frames_.size(); }
  std::size_t cached_bytes() const noexcept { return cached_bytes_; }
  // 当前重排缓冲中仍保留的最早帧 pts（用于倒放判定目标是否已被预算淘汰出窗口）。
  std::optional<std::chrono::nanoseconds> earliest_pts() const noexcept {
    if (frames_.empty()) {
      return std::nullopt;
    }
    return frames_.front().pts;
  }
  // 缓冲中全部可用帧（含 hold 保留帧）的最早 pts。
  std::optional<std::chrono::nanoseconds> min_available_pts() const noexcept {
    if (frames_.empty()) {
      return held_.has_value() ? std::optional<std::chrono::nanoseconds>(held_->pts) : std::nullopt;
    }
    if (!held_.has_value()) {
      return frames_.front().pts;
    }
    return std::min(frames_.front().pts, held_->pts);
  }
  // 本段因预算淘汰过的帧中最大的 pts；有值表示本段前半部已被裁剪，倒放越界时需子窗口回退。
  std::optional<std::chrono::nanoseconds> evicted_max_pts() const noexcept {
    return evicted_max_pts_;
  }
  bool end_of_stream() const noexcept { return end_of_stream_; }

 private:
  bool over_budget() const noexcept;
  void enforce_budget() noexcept;

  Budget budget_{};
  std::vector<hal::DecodedFrame> frames_;  // 按 pts 严格递增
  // hold 语义下最近一次选中的帧；仍可能被重复请求。
  std::optional<hal::DecodedFrame> held_;
  std::size_t cached_bytes_ = 0;
  std::optional<std::chrono::nanoseconds> evicted_max_pts_;
  bool end_of_stream_ = false;
};

}  // namespace mediaflow::pipeline
