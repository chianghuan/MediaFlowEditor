// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/time_base.hpp"

#include <limits>

extern "C" {
#include <libavutil/mathematics.h>
#include <libavutil/rational.h>
}

namespace mediaflow::ffmpeg {
namespace {

constexpr AVRational kNanoseconds{1, 1'000'000'000};

bool valid(Rational time_base) noexcept {
  return time_base.num > 0 && time_base.den > 0;
}

AVRational to_av(Rational time_base) noexcept {
  return AVRational{time_base.num, time_base.den};
}

}  // namespace

bool is_nopts(std::int64_t timestamp) noexcept {
  return timestamp == std::numeric_limits<std::int64_t>::min();
}

std::optional<TimeBaseConversion> to_nanoseconds(std::int64_t timestamp,
                                                 Rational time_base) noexcept {
  if (!valid(time_base)) {
    return std::nullopt;
  }
  if (is_nopts(timestamp)) {
    return TimeBaseConversion{std::chrono::nanoseconds{0}, true};
  }
  const std::int64_t nanoseconds =
      av_rescale_q(timestamp, to_av(time_base), kNanoseconds);
  return TimeBaseConversion{std::chrono::nanoseconds{nanoseconds}, false};
}

std::optional<std::int64_t> from_nanoseconds(std::chrono::nanoseconds timestamp,
                                             Rational time_base) noexcept {
  if (!valid(time_base)) {
    return std::nullopt;
  }
  return av_rescale_q(timestamp.count(), kNanoseconds, to_av(time_base));
}

std::chrono::nanoseconds tick_duration(Rational time_base) noexcept {
  if (!valid(time_base)) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{av_rescale_q(1, to_av(time_base), kNanoseconds)};
}

}  // namespace mediaflow::ffmpeg
