#include "mediaflow/core/runtime/transport.hpp"

#include <cmath>

#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"

namespace mediaflow::core {

Transport::Transport(SerialExecutor& executor) noexcept : executor_(executor) {}

Task<TransportSnapshot> Transport::play() {
  co_await schedule_on(executor_);
  state_ = TransportState::playing;
  co_return snapshot_unlocked();
}

Task<TransportSnapshot> Transport::pause() {
  co_await schedule_on(executor_);
  if (state_ == TransportState::playing) {
    state_ = TransportState::paused;
  }
  co_return snapshot_unlocked();
}

Task<TransportSnapshot> Transport::stop(TokenAdmission& admission) {
  co_await schedule_on(executor_);
  if (state_ != TransportState::stopped) {
    state_ = TransportState::stopped;
    subnanoseconds_ = 0;
    epochs_.seek(admission);
  }
  co_return snapshot_unlocked();
}

Task<Expected<TransportSnapshot>> Transport::seek(std::chrono::nanoseconds position,
                                                  TokenAdmission& admission) {
  co_await schedule_on(executor_);
  if (position < std::chrono::nanoseconds::zero()) {
    co_return ErrorCode::invalid_argument;
  }

  playhead_ = position;
  subnanoseconds_ = 0;
  epochs_.seek(admission);
  co_return snapshot_unlocked();
}

Task<Expected<TransportSnapshot>> Transport::set_speed(double speed,
                                                       TokenAdmission& admission) {
  co_await schedule_on(executor_);
  if (!std::isfinite(speed) || speed <= 0) {
    co_return ErrorCode::invalid_argument;
  }
  if (speed == speed_) {
    co_return snapshot_unlocked();
  }

  speed_ = speed;
  subnanoseconds_ = 0;
  epochs_.seek(admission);
  co_return snapshot_unlocked();
}

Task<TransportSnapshot> Transport::advance(std::chrono::nanoseconds elapsed) {
  co_await schedule_on(executor_);
  if (state_ == TransportState::playing && elapsed > std::chrono::nanoseconds::zero()) {
    const long double scaled =
        static_cast<long double>(elapsed.count()) * speed_ + subnanoseconds_;
    const auto whole = static_cast<std::chrono::nanoseconds::rep>(scaled);
    playhead_ += std::chrono::nanoseconds{whole};
    subnanoseconds_ = scaled - whole;
  }
  co_return snapshot_unlocked();
}

Task<TransportSnapshot> Transport::snapshot() const {
  co_await schedule_on(executor_);
  co_return snapshot_unlocked();
}

TransportSnapshot Transport::snapshot_unlocked() const noexcept {
  return TransportSnapshot{playhead_, speed_, epochs_.current(), state_};
}

}  // namespace mediaflow::core
