#include "mediaflow/core/runtime/token_pump.hpp"

#include <utility>

#include "mediaflow/core/error.hpp"

namespace mediaflow::core {

TokenPump::TokenPump(TokenAdmission& admission, const ClockSource& clock, TokenIssuer issuer)
    : admission_(admission), clock_(clock), issuer_(std::move(issuer)) {}

std::size_t TokenPump::start(const TokenPumpConfig& config) {
  if (started_ || !issuer_) {
    return 0;
  }

  started_ = true;
  running_ = true;
  config_ = config;

  // warmup 预卷：先填 capacity-1 个在途 token，再开始呈现（design D5）。
  const std::size_t capacity = admission_.capacity();
  const std::size_t pre_roll = capacity > 0 ? capacity - 1 : 0;
  std::size_t emitted = 0;
  for (std::size_t index = 0; index < pre_roll; ++index) {
    if (!issue_one()) {
      break;
    }
    ++emitted;
  }
  return emitted;
}

bool TokenPump::pump() {
  if (!running_) {
    return false;
  }
  return issue_one();
}

void TokenPump::stop() noexcept { running_ = false; }

Token TokenPump::make_token() const {
  Token token;
  token.id = next_index_;
  token.epoch = config_.epoch;
  token.timeline_ts = clock_.timestamp(next_index_);
  token.speed = config_.speed;
  token.output_kind = config_.output_kind;
  token.active_tracks = config_.active_tracks;

  const std::chrono::nanoseconds budget =
      config_.deadline_budget.count() > 0 ? config_.deadline_budget : clock_.frame_interval();
  token.deadline = std::chrono::steady_clock::now() + budget;
  token.cancel = config_.cancel;
  return token;
}

bool TokenPump::issue_one() {
  Token token = make_token();
  // seek 与 set_epoch 之间存在竞态：这一拍会拿到已作废的代次。只丢这一帧，
  // 不终止会话——取消不是终态，下一拍用新代次即可继续出帧。
  if (token.cancelled()) {
    ++dropped_;
    ++next_index_;
    return false;
  }

  Expected<TokenAdmission::Slot> slot = admission_.try_acquire(token);
  if (!slot) {
    if (slot.error() == ErrorCode::shutting_down) {
      running_ = false;
      return false;
    }
    // 播放态无空槽即丢帧：时钟照常前进，绝不阻塞调用方（design D5）。
    ++dropped_;
    ++next_index_;
    return false;
  }

  ++next_index_;
  ++issued_;
  issuer_(std::move(token), std::move(slot).value());
  return true;
}

}  // namespace mediaflow::core
