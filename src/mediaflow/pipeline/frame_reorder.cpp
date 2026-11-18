#include "mediaflow/pipeline/frame_reorder.hpp"

#include <utility>

namespace mediaflow::pipeline {

void FrameReorderBuffer::push(hal::DecodedFrame frame) {
  // 已作为「当前帧」保留的重复时间戳同样丢弃，避免同一帧进两次缓冲。
  if (held_.has_value() && held_->pts == frame.pts) {
    return;
  }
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
    std::chrono::nanoseconds target, std::chrono::nanoseconds tolerance, Direction direction,
    bool hold) {
  // 安全点：流结束，或已解出的最大 pts 已达 target（解码器按呈现顺序输出），
  // 或保留帧本身已越过 target。容差只影响候选帧的选取，不降低安全点。
  const bool safe = end_of_stream_ ||
                    (!frames_.empty() && frames_.back().pts >= target) ||
                    (held_.has_value() && held_->pts >= target);
  if (!safe) {
    return std::nullopt;
  }

  const auto after = std::upper_bound(
      frames_.begin(), frames_.end(), target + tolerance,
      [](std::chrono::nanoseconds value, const hal::DecodedFrame& frame) {
        return value < frame.pts;
      });
  if (after == frames_.begin()) {
    // 缓冲里没有不晚于目标的帧；hold 模式下可复用已经选中的当前帧。
    if (hold && held_.has_value() && held_->pts <= target + tolerance) {
      return *held_;
    }
    return std::nullopt;
  }

  const auto selected = after - 1;
  hal::DecodedFrame frame = *selected;
  if (direction == Direction::forward) {
    // 正放：目标之前的帧不再需要；hold 时把选中帧留在缓冲里继续复用。
    if (hold) {
      frames_.erase(frames_.begin(), selected);
      held_ = frame;
    } else {
      frames_.erase(frames_.begin(), selected + 1);
      held_.reset();
    }
  } else {
    // 倒放：目标之后的帧不再需要；低处帧留给后续更早的目标。
    if (hold) {
      frames_.erase(selected + 1, frames_.end());
      held_ = frame;
    } else {
      frames_.erase(selected, frames_.end());
      held_.reset();
    }
  }
  return frame;
}

}  // namespace mediaflow::pipeline
