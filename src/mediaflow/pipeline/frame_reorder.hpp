#pragma once

// 解码产物重排缓冲（design: B 帧重排与呈现顺序 / D14 按时间索引）。
//
// 契约：
//  - 解码器按呈现顺序（pts）产出帧，与本项目使用的 FFmpeg/平台解码器一致；
//    因此本层不做重排深度猜测，也不引入固定窗口；
//  - 缓冲按 pts 有序保存产物，并按目标时刻取「不晚于 target 的最近一帧」；
//  - 只有已解出的最大 pts 越过 target（或流结束）才允许释放，避免目标帧尚未到达；
//  - 释放即从缓冲移除，不保留「最近一帧」；flush/seek 时整体清空。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <vector>

#include "mediaflow/hal/video_decoder.hpp"

namespace mediaflow::pipeline {

class FrameReorderBuffer {
 public:
  // 按 pts 有序插入；相同 pts 只保留先到的帧，保证结果确定。
  void push(hal::DecodedFrame frame);

  // 标记流结束：此后不再等待更晚的帧，剩余帧可全部按呈现顺序释放。
  void mark_end() noexcept { end_of_stream_ = true; }

  // 取 target 时刻应呈现的帧（pts <= target 中最大者）。
  // 返回 nullopt 表示安全点尚未到达，或缓冲中没有不晚于 target 的帧。
  std::optional<hal::DecodedFrame> take_for(std::chrono::nanoseconds target);

  // seek / 不连续 / 代次切换：整体清空，不残留跨段状态。
  void clear() noexcept {
    frames_.clear();
    end_of_stream_ = false;
  }

  bool empty() const noexcept { return frames_.empty(); }
  std::size_t size() const noexcept { return frames_.size(); }
  bool end_of_stream() const noexcept { return end_of_stream_; }

 private:
  std::vector<hal::DecodedFrame> frames_;  // 按 pts 严格递增
  bool end_of_stream_ = false;
};

}  // namespace mediaflow::pipeline
