// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 容器时间基与纳秒之间的换算。
//
// 约束（design D3）：
// 1. 容器时间基只在 ffmpeg 子树内出现；本头用本地 Rational 表达，不引入 libav 类型。
// 2. 对外统一 std::chrono::nanoseconds，换算集中在这一处，避免各后端重复实现。
// 3. AV_NOPTS_VALUE 不当作合法时间：返回 substituted 标记，由调用方记录一次诊断。

#include <chrono>
#include <cstdint>
#include <optional>

namespace mediaflow::ffmpeg {

// 与容器时间基同构的有理数；num/den 必须为正。
struct Rational {
  std::int32_t num = 1;
  std::int32_t den = 1;
};

struct TimeBaseConversion {
  std::chrono::nanoseconds value{0};
  // 输入是 AV_NOPTS_VALUE：value 为兜底 0，调用方必须记录一次诊断。
  bool substituted = false;
};

// 判断容器库的「无时间戳」哨兵值。
bool is_nopts(std::int64_t timestamp) noexcept;

// 时间基刻度 -> 纳秒。time_base 非法时返回 nullopt。
std::optional<TimeBaseConversion> to_nanoseconds(std::int64_t timestamp,
                                                 Rational time_base) noexcept;

// 纳秒 -> 时间基刻度（就近取整）。time_base 非法时返回 nullopt。
std::optional<std::int64_t> from_nanoseconds(std::chrono::nanoseconds timestamp,
                                             Rational time_base) noexcept;

// 一个时间基刻度对应的纳秒；时间基非法时返回 0。
std::chrono::nanoseconds tick_duration(Rational time_base) noexcept;

}  // namespace mediaflow::ffmpeg
