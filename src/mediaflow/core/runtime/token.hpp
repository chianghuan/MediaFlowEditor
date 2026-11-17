#pragma once

// 控制面 token：表达「需要时间线上某一时刻的一帧」。
// 当前仅定义数据形态；槽位准入、取消和发放策略分别由后续任务实现。

#include <chrono>
#include <cstdint>
#include <vector>

namespace mediaflow::core {

using TokenId = std::uint64_t;
using TrackId = std::uint32_t;
using ClipId = std::uint64_t;

enum class OutputKind {
  playback,
  export_,
};

struct Token {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  std::chrono::nanoseconds timeline_ts{0};
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  std::vector<TrackId> active_tracks;
};

}  // namespace mediaflow::core
