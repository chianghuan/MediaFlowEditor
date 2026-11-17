#include "mediaflow/pipeline/frame_reorder.hpp"

#include <utility>

namespace mediaflow::pipeline {

void FrameReorderBuffer::push(hal::DecodedFrame frame) {
  for (auto it = frames_.begin(); it != frames_.end(); ++it) {
    if (it->pts == frame.pts) {
      // 重复时间戳：保留先到的帧，后到的丢弃，避免输出不确定。
      return;
    }
    if (frame.pts < it->pts) {
      frames_.insert(it, std::move(frame));
      return;
    }
  }
  frames_.push_back(std::move(frame));
}

std::optional<hal::DecodedFrame> FrameReorderBuffer::take_for(
    std::chrono::nanoseconds target) {
  if (frames_.empty()) {
    return std::nullopt;
  }

  // 安全点：流结束，或已解出的最大 pts 已达 target（解码器按呈现顺序输出）。
  const bool safe = end_of_stream_ || frames_.back().pts >= target;
  if (!safe) {
    return std::nullopt;
  }

  const auto after = std::upper_bound(
      frames_.begin(), frames_.end(), target,
      [](std::chrono::nanoseconds value, const hal::DecodedFrame& frame) {
        return value < frame.pts;
      });
  if (after == frames_.begin()) {
    // 已解出的帧都晚于 target：目标帧尚未到达。
    return std::nullopt;
  }

  auto selected = after - 1;
  hal::DecodedFrame frame = std::move(*selected);
  frames_.erase(frames_.begin(), selected + 1);
  return frame;
}

}  // namespace mediaflow::pipeline
