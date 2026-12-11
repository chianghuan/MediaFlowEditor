// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/transport.hpp"

#include <cmath>

#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"

namespace mediaflow::core {

Transport::Transport(SerialExecutor& executor) noexcept : executor_(executor) {}

Task<TransportSnapshot> Transport::play(TimePoint at) {
  co_await schedule_on(executor_);
  if (state_ != TransportState::playing) {
    state_ = TransportState::playing;
    // 从当前冻结的播放头重新锚定；resume 不产生新 epoch。
    anchor_now_ = at;
    anchored_ = true;
  }
  co_return snapshot_at(at);
}

Task<TransportSnapshot> Transport::pause(TimePoint at) {
  co_await schedule_on(executor_);
  if (state_ == TransportState::playing) {
    // 在 at 处结算，之后位置冻结不再随墙钟前进。
    playhead_ = position_at(at);
    subnanoseconds_ = 0;
    anchored_ = false;
    state_ = TransportState::paused;
  }
  co_return snapshot_at(at);
}

Task<TransportSnapshot> Transport::pause_at(std::chrono::nanoseconds playhead) {
  co_await schedule_on(executor_);
  if (state_ == TransportState::playing) {
    playhead_ = playhead > std::chrono::nanoseconds::zero() ? playhead
                                                            : std::chrono::nanoseconds::zero();
    subnanoseconds_ = 0;
    anchored_ = false;
    state_ = TransportState::paused;
  }
  co_return snapshot_at(now());
}

Task<TransportSnapshot> Transport::stop(TokenAdmission& admission, TimePoint at) {
  co_await schedule_on(executor_);
  if (state_ != TransportState::stopped) {
    playhead_ = position_at(at);
    subnanoseconds_ = 0;
    anchored_ = false;
    state_ = TransportState::stopped;
    epochs_.seek(admission);
  }
  co_return snapshot_at(at);
}

Task<Expected<TransportSnapshot>> Transport::seek(std::chrono::nanoseconds position,
                                                  TokenAdmission& admission, TimePoint at) {
  co_await schedule_on(executor_);
  if (position < std::chrono::nanoseconds::zero()) {
    co_return ErrorCode::invalid_argument;
  }

  playhead_ = position;
  subnanoseconds_ = 0;
  if (state_ == TransportState::playing) {
    anchor_now_ = at;
    anchored_ = true;
  } else {
    anchored_ = false;
  }
  epochs_.seek(admission);
  co_return snapshot_at(at);
}

Task<Expected<TransportSnapshot>> Transport::scrub_advance(std::chrono::nanoseconds position,
                                                           TimePoint at) {
  co_await schedule_on(executor_);
  if (position < std::chrono::nanoseconds::zero()) {
    co_return ErrorCode::invalid_argument;
  }

  playhead_ = position;
  subnanoseconds_ = 0;
  anchored_ = false;
  epochs_.advance();
  co_return snapshot_at(at);
}

Task<TransportSnapshot> Transport::scrub_settle(TokenAdmission& admission, TimePoint at) {
  co_await schedule_on(executor_);
  epochs_.settle(admission);
  co_return snapshot_at(at);
}

Task<Expected<TransportSnapshot>> Transport::set_speed(double speed, TokenAdmission& admission,
                                                       TimePoint at) {
  co_await schedule_on(executor_);
  if (!std::isfinite(speed) || speed <= 0) {
    co_return ErrorCode::invalid_argument;
  }
  if (speed == speed_) {
    co_return snapshot_at(at);
  }

  // 先按旧速率结算到 at，再以新速率重锚，避免变速点前后重复计时。
  playhead_ = position_at(at);
  subnanoseconds_ = 0;
  speed_ = speed;
  if (state_ == TransportState::playing) {
    anchor_now_ = at;
    anchored_ = true;
  }
  epochs_.seek(admission);
  co_return snapshot_at(at);
}

Task<TransportSnapshot> Transport::advance(std::chrono::nanoseconds elapsed) {
  co_await schedule_on(executor_);
  if (state_ == TransportState::playing && elapsed > std::chrono::nanoseconds::zero()) {
    const long double scaled =
        static_cast<long double>(elapsed.count()) * speed_ + subnanoseconds_;
    const auto whole = static_cast<std::chrono::nanoseconds::rep>(scaled);
    playhead_ += std::chrono::nanoseconds{whole};
    subnanoseconds_ = scaled - whole;
    // 名义推进后重锚，随后的位置查询不会再把同一段墙钟时间算一次。
    if (anchored_) {
      anchor_now_ = now();
    }
  }
  co_return snapshot_at(now());
}

Task<TransportSnapshot> Transport::position(TimePoint at) const {
  co_await schedule_on(executor_);
  co_return snapshot_at(at);
}

Task<TransportSnapshot> Transport::snapshot(TimePoint at) const {
  co_await schedule_on(executor_);
  co_return snapshot_at(at);
}

std::chrono::nanoseconds Transport::position_at(TimePoint at) const noexcept {
  if (state_ != TransportState::playing || !anchored_) {
    return playhead_;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(at - anchor_now_);
  if (elapsed <= std::chrono::nanoseconds::zero()) {
    return playhead_;
  }
  const long double scaled =
      static_cast<long double>(elapsed.count()) * speed_ + subnanoseconds_;
  const auto whole = static_cast<std::chrono::nanoseconds::rep>(scaled);
  return playhead_ + std::chrono::nanoseconds{whole};
}

TransportSnapshot Transport::snapshot_at(TimePoint at) const noexcept {
  return TransportSnapshot{position_at(at), speed_, epochs_.current(), state_};
}

}  // namespace mediaflow::core
