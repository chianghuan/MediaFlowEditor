// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/playback_clock.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {
namespace {

std::int64_t to_steady_ns(std::chrono::steady_clock::time_point tp) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

}  // namespace

PlaybackClock::PlaybackClock(PlaybackClockConfig config, NowFn now)
    : now_(std::move(now)),
      startup_grace_ns_(std::max<std::int64_t>(
          0, std::chrono::duration_cast<std::chrono::nanoseconds>(config.audio_startup_grace)
                 .count())),
      stall_threshold_ns_(std::max<std::int64_t>(
          1, std::chrono::duration_cast<std::chrono::nanoseconds>(config.audio_stall_threshold)
                 .count())),
      wall_(now_),
      audio_(config.sample_rate, now_) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  const std::int64_t now_ns = to_steady_ns(current_time());
  reset_wall_ns_.store(now_ns, std::memory_order_relaxed);
  audio_last_tick_wall_ns_.store(now_ns, std::memory_order_relaxed);
  fallback_anchor_wall_ns_.store(now_ns, std::memory_order_relaxed);
}

PlaybackClock::TimePoint PlaybackClock::current_time() const noexcept { return now_(); }

void PlaybackClock::reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                          bool running, TimePoint at, bool audio_expected,
                          std::uint32_t sample_rate) noexcept {
  const double effective_speed = speed > 0.0 ? speed : 1.0;
  const std::int64_t at_ns = to_steady_ns(at);
  const std::int64_t playhead_ns = playhead.count();

  {
    std::lock_guard<std::mutex> lock(fallback_mutex_);
    fallback_active_.store(false, std::memory_order_release);
    fallback_anchor_playhead_ns_.store(playhead_ns, std::memory_order_release);
    fallback_anchor_wall_ns_.store(at_ns, std::memory_order_release);
  }

  wall_.update(playhead, effective_speed, epoch, running, at);
  audio_.reset_anchor(playhead, effective_speed, epoch, running, sample_rate);

  anchor_playhead_ns_.store(playhead_ns, std::memory_order_release);
  reset_wall_ns_.store(at_ns, std::memory_order_release);
  speed_.store(effective_speed, std::memory_order_release);
  epoch_.store(epoch, std::memory_order_release);
  audio_ever_ticked_.store(false, std::memory_order_release);
  audio_last_tick_wall_ns_.store(at_ns, std::memory_order_release);
  audio_expected_.store(running && audio_expected, std::memory_order_release);
  last_reported_ns_.store(playhead_ns, std::memory_order_release);
  running_.store(running, std::memory_order_release);
}

void PlaybackClock::reset(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                          bool running, bool audio_expected, std::uint32_t sample_rate) noexcept {
  reset(playhead, speed, epoch, running, current_time(), audio_expected, sample_rate);
}

void PlaybackClock::on_audio_consumed(std::size_t frames,
                                      std::chrono::nanoseconds device_latency) noexcept {
  audio_.on_frames_consumed(frames, device_latency);
  if (frames > 0) {
    audio_last_tick_wall_ns_.store(to_steady_ns(current_time()), std::memory_order_release);
    audio_ever_ticked_.store(true, std::memory_order_release);
  }
}

std::int64_t PlaybackClock::clamp_monotonic(std::int64_t candidate_ns) const noexcept {
  std::int64_t prev = last_reported_ns_.load(std::memory_order_acquire);
  while (candidate_ns > prev) {
    if (last_reported_ns_.compare_exchange_weak(prev, candidate_ns, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
      return candidate_ns;
    }
  }
  return prev;
}

std::int64_t PlaybackClock::latch_or_eval_fallback(std::int64_t now_ns,
                                                   std::int64_t seed_playhead_ns,
                                                   double speed) const noexcept {
  if (!fallback_active_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(fallback_mutex_);
    if (!fallback_active_.load(std::memory_order_relaxed)) {
      const std::int64_t floor_ns = last_reported_ns_.load(std::memory_order_acquire);
      const std::int64_t anchor = std::max(seed_playhead_ns, floor_ns);
      fallback_anchor_playhead_ns_.store(anchor, std::memory_order_release);
      fallback_anchor_wall_ns_.store(now_ns, std::memory_order_release);
      fallback_active_.store(true, std::memory_order_release);
    }
  }
  const std::int64_t anchor_ns = fallback_anchor_playhead_ns_.load(std::memory_order_acquire);
  const std::int64_t anchor_wall_ns = fallback_anchor_wall_ns_.load(std::memory_order_acquire);
  const std::int64_t elapsed_ns = now_ns > anchor_wall_ns ? (now_ns - anchor_wall_ns) : 0;
  const auto scaled =
      static_cast<std::int64_t>(static_cast<long double>(elapsed_ns) * speed);
  return anchor_ns + scaled;
}

PlaybackClockMode PlaybackClock::mode() const noexcept {
  if (!running_.load(std::memory_order_acquire) ||
      !audio_expected_.load(std::memory_order_acquire)) {
    return PlaybackClockMode::wall;
  }
  if (fallback_active_.load(std::memory_order_acquire)) {
    return PlaybackClockMode::audio_fallback;
  }
  const std::int64_t now_ns = to_steady_ns(current_time());
  if (!audio_ever_ticked_.load(std::memory_order_acquire)) {
    const std::int64_t reset_ns = reset_wall_ns_.load(std::memory_order_acquire);
    return (now_ns - reset_ns) >= startup_grace_ns_ ? PlaybackClockMode::audio_fallback
                                                    : PlaybackClockMode::audio_starting;
  }
  const std::int64_t last_tick_ns = audio_last_tick_wall_ns_.load(std::memory_order_acquire);
  if ((now_ns - last_tick_ns) > stall_threshold_ns_) {
    return PlaybackClockMode::audio_fallback;
  }
  return PlaybackClockMode::audio_master;
}

MediaClockSnapshot PlaybackClock::snapshot() const noexcept {
  const bool running = running_.load(std::memory_order_acquire);
  const std::uint64_t epoch = epoch_.load(std::memory_order_acquire);
  const double speed = speed_.load(std::memory_order_acquire);
  const std::int64_t anchor_ns = anchor_playhead_ns_.load(std::memory_order_acquire);

  if (!running) {
    return MediaClockSnapshot{std::chrono::nanoseconds{anchor_ns}, speed, epoch, false};
  }

  if (!audio_expected_.load(std::memory_order_acquire)) {
    MediaClockSnapshot snap = wall_.snapshot();
    snap.playhead = std::chrono::nanoseconds{clamp_monotonic(snap.playhead.count())};
    return snap;
  }

  const std::int64_t now_ns = to_steady_ns(current_time());
  if (fallback_active_.load(std::memory_order_acquire)) {
    const std::int64_t fb = latch_or_eval_fallback(now_ns, anchor_ns, speed);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic(fb)}, speed, epoch, true};
  }

  if (!audio_ever_ticked_.load(std::memory_order_acquire)) {
    const std::int64_t reset_ns = reset_wall_ns_.load(std::memory_order_acquire);
    if ((now_ns - reset_ns) < startup_grace_ns_) {
      return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic(anchor_ns)}, speed, epoch,
                                true};
    }
    const std::int64_t fb = latch_or_eval_fallback(now_ns, anchor_ns, speed);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic(fb)}, speed, epoch, true};
  }

  const std::int64_t last_tick_ns = audio_last_tick_wall_ns_.load(std::memory_order_acquire);
  if ((now_ns - last_tick_ns) > stall_threshold_ns_) {
    const MediaClockSnapshot audio_snap = audio_.snapshot();
    const std::int64_t fb = latch_or_eval_fallback(now_ns, audio_snap.playhead.count(), speed);
    return MediaClockSnapshot{std::chrono::nanoseconds{clamp_monotonic(fb)}, speed, epoch, true};
  }

  MediaClockSnapshot audio_snap = audio_.snapshot();
  audio_snap.playhead = std::chrono::nanoseconds{clamp_monotonic(audio_snap.playhead.count())};
  return audio_snap;
}

}  // namespace mediaflow::core
