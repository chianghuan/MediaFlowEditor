// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 时钟源的最小消费面（design D6）：pump 只向时钟要「第 n 个 token 的时间线时刻」，
// 不承担时钟职责。Transport/播放时钟实体属 playback-sync change；本期只提供
// 固定帧率的纯计算实现。
//
// 精度约定：
// 1. 帧时刻按「帧独立」计算：t(n) = floor(n * den * 1e9 / num)，绝不用截断后的
//    帧间隔累加。30fps 若按 33'333'333ns 累加，10s 处会短 100ns，边界处选到上一帧。
// 2. int64 纳秒的表示范围约 ±292 年，远超任何时间线；计算用商余分解，
//    避免 index * 1e9 这类会提前溢出的中间值。

#include <cassert>
#include <chrono>
#include <cstdint>

namespace mediaflow::core {

// 有理数帧率：精确表达 30/1、60/1 及 24000/1001 (23.976)、30000/1001 (29.97)、60000/1001 (59.94)。
struct RationalFps {
  std::uint32_t num = 30;
  std::uint32_t den = 1;

  constexpr RationalFps() noexcept = default;
  constexpr RationalFps(std::uint32_t numerator, std::uint32_t denominator = 1) noexcept
      : num(numerator), den(denominator) {}

  constexpr bool valid() const noexcept { return num > 0 && den > 0; }
  friend constexpr bool operator==(const RationalFps&, const RationalFps&) noexcept = default;
};

class ClockSource {
 public:
  virtual ~ClockSource() = default;

  // 第 index 个 token 对应的时间线时刻。
  virtual std::chrono::nanoseconds timestamp(std::uint64_t index) const = 0;

  // 名义帧间隔：用于 deadline 预算与 warmup 步进。
  virtual std::chrono::nanoseconds frame_interval() const = 0;
};

// 固定帧率时钟：支持有理帧率（如 30/1、30000/1001），纯函数、无状态。
class FixedIntervalClock final : public ClockSource {
 public:
  explicit FixedIntervalClock(std::uint32_t fps_numerator,
                              std::uint32_t fps_denominator = 1) noexcept
      : numerator_(fps_numerator), denominator_(fps_denominator) {
    assert(numerator_ > 0 && denominator_ > 0);
  }

  explicit FixedIntervalClock(RationalFps fps) noexcept
      : numerator_(fps.num), denominator_(fps.den) {
    assert(fps.valid());
  }

  // 在静默屏障期（无在途 TokenPump 时）切换目标帧率，供 Player / Exporter retarget 使用。
  void set_fps(RationalFps fps) noexcept {
    assert(fps.valid());
    numerator_ = fps.num;
    denominator_ = fps.den;
  }

  RationalFps fps() const noexcept { return RationalFps{numerator_, denominator_}; }

  std::chrono::nanoseconds timestamp(std::uint64_t index) const override {
    // floor(index * den * 1e9 / num)：先取整秒部分，再处理余数，避免中间乘积溢出。
    const std::uint64_t scaled = index * denominator_;
    const std::uint64_t whole = scaled / numerator_;
    const std::uint64_t remainder = scaled % numerator_;
    const std::uint64_t ns =
        whole * 1'000'000'000ULL + (remainder * 1'000'000'000ULL) / numerator_;
    return std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(ns)};
  }

  std::chrono::nanoseconds frame_interval() const override { return timestamp(1); }

  std::uint32_t fps_numerator() const noexcept { return numerator_; }
  std::uint32_t fps_denominator() const noexcept { return denominator_; }

 private:
  std::uint32_t numerator_;
  std::uint32_t denominator_;
};

}  // namespace mediaflow::core
