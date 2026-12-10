// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/media_clock.hpp"

#include <utility>

namespace mediaflow::core {

WallMediaClock::WallMediaClock(NowFn now) : now_(std::move(now)) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
  anchor_wall_ = current_time();
}

WallMediaClock::TimePoint WallMediaClock::current_time() const noexcept { return now_(); }

void WallMediaClock::update(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                            bool running, TimePoint at) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  anchor_playhead_ = playhead;
  anchor_wall_ = at;
  speed_ = speed > 0.0 ? speed : 1.0;
  epoch_ = epoch;
  running_ = running;
}

void WallMediaClock::update(std::chrono::nanoseconds playhead, double speed, std::uint64_t epoch,
                            bool running) noexcept {
  update(playhead, speed, epoch, running, current_time());
}

MediaClockSnapshot WallMediaClock::snapshot() const noexcept {
  std::chrono::nanoseconds anchor_playhead{0};
  TimePoint anchor_wall{};
  double speed = 1.0;
  std::uint64_t epoch = 0;
  bool running = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    anchor_playhead = anchor_playhead_;
    anchor_wall = anchor_wall_;
    speed = speed_;
    epoch = epoch_;
    running = running_;
  }

  std::chrono::nanoseconds playhead = anchor_playhead;
  if (running) {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(current_time() - anchor_wall);
    if (elapsed > std::chrono::nanoseconds::zero()) {
      const long double scaled = static_cast<long double>(elapsed.count()) * speed;
      playhead += std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(scaled)};
    }
  }
  return MediaClockSnapshot{playhead, speed, epoch, running};
}

}  // namespace mediaflow::core
