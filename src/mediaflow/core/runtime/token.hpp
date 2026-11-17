#pragma once

// 控制面 token：表达「需要时间线上某一时刻的一帧」。
// 当前仅定义数据形态；槽位准入、取消和发放策略分别由后续任务实现。
//
// cancel 是会话级取消视图的只读副本，epoch 是本 token 发放时的快照；阶段在
// 检查点调用 cancelled() 判断硬取消，scrub 阶段可调用 stale() 判断软过期。

#include <chrono>
#include <cstdint>
#include <vector>

#include "mediaflow/core/runtime/cancel_view.hpp"

namespace mediaflow::core {

using TokenId = std::uint64_t;
using TrackId = std::uint32_t;
using ClipId = std::uint64_t;

enum class OutputKind {
  playback,
  export_,
};

// scrub 请求的精度契约：exact 解码到目标；keyframe 只要求目标前最近的关键帧。
enum class SeekAccuracy {
  exact,
  keyframe,
};

// UI 拖动产生的请求提示。active=false 表示普通播放/导出的精确请求。
struct ScrubHint {
  // tolerance 下限：低于 1ms 的取值一律按 1ms 处理，避免时间基换算误差造成零窗口。
  static constexpr std::chrono::nanoseconds kMinTolerance = std::chrono::milliseconds{1};

  bool active = false;
  SeekAccuracy accuracy = SeekAccuracy::exact;
  // +1 向前拖动，-1 向后拖动；用于决定是否允许顺序续解。
  std::int64_t direction = 1;
  // 落点可接受半径（前后对称）：|actual - target| <= tolerance 的帧都允许采纳。
  // 读取方应使用 effective_tolerance()，不要直接比较原始值。
  std::chrono::nanoseconds tolerance = kMinTolerance;

  std::chrono::nanoseconds effective_tolerance() const noexcept {
    return tolerance < kMinTolerance ? kMinTolerance : tolerance;
  }
};

struct Token {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  std::chrono::nanoseconds timeline_ts{0};
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  std::vector<TrackId> active_tracks;
  ScrubHint scrub;
  // 取消判据；默认构造表示无取消源（离线/测试直接驱动时恒为 false）。
  CancelView cancel;

  // 硬取消：必须停止工作且不得输出（settle、停止、容量驱逐）。
  bool cancelled() const noexcept { return cancel.cancelled(epoch); }

  // 软过期：不是最新目标，但已解出的帧仍可上屏（scrub）。
  bool stale() const noexcept { return cancel.stale(epoch); }
};

}  // namespace mediaflow::core
