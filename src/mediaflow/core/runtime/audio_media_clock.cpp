// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_media_clock.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {
namespace {

// 回调间隙的墙钟插值上限：平滑两次硬件回调之间的视频查时（如 10~20ms 间隔），
// 同时防止音频设备意外卡死时视频无限向前外插。
constexpr std::chrono::nanoseconds kMaxWallInterpolation = std::chrono::milliseconds(50);

std::int64_t to_steady_ns(std::chrono::steady_clock::time_point tp) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

}  // namespace

AudioMediaClock::AudioMediaClock(std::uint32_t sample_rate, NowFn now)
    : now_(std::move(now)), sample_rate_(sample_rate > 0 ? sample_rate : 48000) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  last_callback_wall_ns_.store(to_steady_ns(current_time()), std::memory_order_relaxed);
}

AudioMediaClock::TimePoint AudioMediaClock::current_time() const noexcept { return now_(); }

void AudioMediaClock::reset_anchor(std::chrono::nanoseconds playhead, double speed,
                                   std::uint64_t epoch, bool running,
                                   std::uint32_t sample_rate) noexcept {
  if (sample_rate > 0) {
    sample_rate_.store(sample_rate, std::memory_order_release);
  }
  anchor_playhead_ns_.store(playhead.count(), std::memory_order_release);
  speed_.store(speed > 0.0 ? speed : 1.0, std::memory_order_release);
  epoch_.store(epoch, std::memory_order_release);
  consumed_frames_.store(0, std::memory_order_release);
  last_callback_wall_ns_.store(to_steady_ns(current_time()), std::memory_order_release);
  running_.store(running, std::memory_order_release);
}

void AudioMediaClock::on_frames_consumed(std::size_t frames,
                                         std::chrono::nanoseconds device_latency) noexcept {
  if (frames > 0) {
    consumed_frames_.fetch_add(frames, std::memory_order_release);
    last_callback_wall_ns_.store(to_steady_ns(current_time()), std::memory_order_release);
  }
  device_latency_ns_.store(std::max<std::int64_t>(0, device_latency.count()),
                           std::memory_order_release);
}

MediaClockSnapshot AudioMediaClock::snapshot() const noexcept {
  const bool running = running_.load(std::memory_order_acquire);
  const std::uint64_t epoch = epoch_.load(std::memory_order_acquire);
  const double speed = speed_.load(std::memory_order_acquire);
  const std::int64_t anchor_ns = anchor_playhead_ns_.load(std::memory_order_acquire);
  const std::uint32_t rate = sample_rate_.load(std::memory_order_acquire);
  const std::uint64_t consumed = consumed_frames_.load(std::memory_order_acquire);
  const std::int64_t latency_ns = device_latency_ns_.load(std::memory_order_acquire);

  std::int64_t audio_ns = 0;
  if (rate > 0 && consumed > 0) {
    const long double played_ns = static_cast<long double>(consumed) * 1'000'000'000.0L /
                                  static_cast<long double>(rate);
    audio_ns = static_cast<std::int64_t>(played_ns);
  }

  std::int64_t interp_ns = 0;
  if (running) {
    const std::int64_t now_ns = to_steady_ns(current_time());
    const std::int64_t last_ns = last_callback_wall_ns_.load(std::memory_order_acquire);
    if (now_ns > last_ns) {
      interp_ns = std::min<std::int64_t>(now_ns - last_ns, kMaxWallInterpolation.count());
    }
  }

  // 扣除硬件输出延迟（不低于 anchor，避免刚开播时时间线倒退为负值）。
  const std::int64_t effective_elapsed = std::max<std::int64_t>(0, audio_ns + interp_ns - latency_ns);
  const auto scaled = static_cast<std::int64_t>(static_cast<long double>(effective_elapsed) * speed);
  return MediaClockSnapshot{std::chrono::nanoseconds{anchor_ns + scaled}, speed, epoch, running};
}

}  // namespace mediaflow::core
