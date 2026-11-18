#pragma once

// 控制面 token：表达「需要时间线上某一时刻的一帧」。
// 当前仅定义数据形态；槽位准入、取消和发放策略分别由后续任务实现。
//
// cancel 是会话级取消视图的只读副本，epoch 是本 token 发放时的快照；阶段在
// 检查点调用 cancelled() 判断硬取消，scrub 阶段可调用 stale() 判断软过期。

#include <algorithm>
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

// 单条轨道在某一时刻的素材请求（控制面按 Timeline 解析后写入 token）。
//
// source_ts 已经是源时刻（warp 结果），解码层不再解释 trim / speed；片段边界
// source_in / source_out 随请求下发，用于区分「编辑语义已无素材」与「暂时缺帧」。
// source 标识素材：同一轨道的相邻片段可指向不同文件，解码会话据此切换。
struct ClipRequest {
  TrackId track = 0;
  ClipId clip_id = 0;
  std::uint64_t source = 0;
  std::chrono::nanoseconds source_ts{0};
  std::chrono::nanoseconds source_in{0};
  std::chrono::nanoseconds source_out{0};
  double speed = 1.0;
  bool reversed = false;
  std::uint32_t layer = 0;
};

struct Token {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  std::chrono::nanoseconds timeline_ts{0};
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  // 活动轨道（升序去重）。clip_plan 为 false 时空表示「全部已编译轨道」。
  std::vector<TrackId> active_tracks;
  // clip_plan 为 true 表示控制面已按时间线解析过本拍：clips 是唯一的素材来源，
  // active_tracks 只包含 clips 中出现的轨道；两者都为空即「此刻无任何素材」。
  bool clip_plan = false;
  std::vector<ClipRequest> clips;
  ScrubHint scrub;
  // 取消判据；默认构造表示无取消源（离线/测试直接驱动时恒为 false）。
  CancelView cancel;

  // 硬取消：必须停止工作且不得输出（settle、停止、容量驱逐）。
  bool cancelled() const noexcept { return cancel.cancelled(epoch); }

  // 软过期：不是最新目标，但已解出的帧仍可上屏（scrub）。
  bool stale() const noexcept { return cancel.stale(epoch); }
};

// 轨道是否需要在本拍执行链。clip_plan 下严格按解析结果；旧语义下空列表表示全部。
inline bool track_is_active(const Token& token, TrackId track) noexcept {
  if (token.clip_plan) {
    return std::find(token.active_tracks.begin(), token.active_tracks.end(), track) !=
           token.active_tracks.end();
  }
  if (token.active_tracks.empty()) {
    return true;
  }
  return std::find(token.active_tracks.begin(), token.active_tracks.end(), track) !=
         token.active_tracks.end();
}

}  // namespace mediaflow::core
