// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/timestamp_unwrapper.hpp"

#include <algorithm>

namespace mediaflow::ffmpeg {
namespace {

std::int64_t ticks_for(std::chrono::nanoseconds interval, Rational time_base) noexcept {
  const auto ticks = from_nanoseconds(interval, time_base);
  return ticks.has_value() ? std::max<std::int64_t>(*ticks, 0) : 0;
}

std::chrono::nanoseconds nanoseconds_for(std::int64_t ticks, Rational time_base) noexcept {
  const auto converted = to_nanoseconds(ticks, time_base);
  return converted.has_value() ? converted->value : std::chrono::nanoseconds{0};
}

}  // namespace

TimestampUnwrapper::TimestampUnwrapper(TimestampUnwrapperConfig config) noexcept
    : config_(config),
      nominal_ticks_(ticks_for(config.nominal_interval, config.time_base)) {}

void TimestampUnwrapper::reset() noexcept {
  started_ = false;
  last_raw_ = 0;
  unwrapped_ticks_ = 0;
  last_output_ = std::chrono::nanoseconds{0};
}

void TimestampUnwrapper::rebase(std::int64_t raw_timestamp,
                                std::chrono::nanoseconds timeline) noexcept {
  started_ = true;
  last_raw_ = raw_timestamp;
  const auto ticks = from_nanoseconds(timeline, config_.time_base);
  unwrapped_ticks_ = ticks.value_or(0);
  last_output_ = timeline;
}

std::chrono::nanoseconds TimestampUnwrapper::effective_threshold() const noexcept {
  if (config_.discontinuity_threshold.count() > 0) {
    return config_.discontinuity_threshold;
  }
  return std::max<std::chrono::nanoseconds>(
      std::chrono::seconds{1}, config_.nominal_interval * 2);
}

UnwrappedTimestamp TimestampUnwrapper::unwrap(std::int64_t raw_timestamp) noexcept {
  if (!started_) {
    started_ = true;
    last_raw_ = raw_timestamp;
    unwrapped_ticks_ = 0;
    last_output_ = std::chrono::nanoseconds{0};
    return UnwrappedTimestamp{std::chrono::nanoseconds{0}, false};
  }

  const std::int64_t raw_delta = raw_timestamp - last_raw_;
  std::int64_t ticks_delta = 0;
  bool discontinuity = false;

  if (config_.wrap_bits > 0 && config_.wrap_bits < 64) {
    // 模增量：跨越回绕时仍视为前进；落在后半区视为回退。
    const std::int64_t modulus = std::int64_t{1} << config_.wrap_bits;
    const std::int64_t wrapped = ((raw_delta % modulus) + modulus) % modulus;
    if (wrapped < modulus / 2) {
      ticks_delta = wrapped;
    } else {
      discontinuity = true;
    }
  } else if (raw_delta < 0) {
    discontinuity = true;
  } else {
    ticks_delta = raw_delta;
  }

  if (!discontinuity &&
      nanoseconds_for(ticks_delta, config_.time_base) > effective_threshold()) {
    discontinuity = true;
  }

  if (discontinuity) {
    // 按名义间隔重基；名义间隔未知时至少前进一个刻度，保证严格递增。
    ticks_delta = nominal_ticks_ > 0 ? nominal_ticks_ : 1;
  }

  unwrapped_ticks_ += ticks_delta;
  last_raw_ = raw_timestamp;

  std::chrono::nanoseconds output = nanoseconds_for(unwrapped_ticks_, config_.time_base);
  if (output <= last_output_) {
    output = last_output_ + std::chrono::nanoseconds{1};
  }
  last_output_ = output;
  return UnwrappedTimestamp{output, discontinuity};
}

}  // namespace mediaflow::ffmpeg
