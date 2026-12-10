// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/token_pump.hpp"

#include <algorithm>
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
  config_ = config;
  next_index_ = 0;
  return begin_session();
}

std::size_t TokenPump::restart(const TokenPumpConfig& config, TokenId start_index) {
  if (!issuer_) {
    return 0;
  }

  // 重新起泵不复用已作废的会话状态：帧号由控制面按播放头换算后显式给出，
  // 统计量（issued/dropped）保留为累计值。
  started_ = true;
  config_ = config;
  next_index_ = start_index;
  return begin_session();
}

std::size_t TokenPump::begin_session() {
  running_ = true;

  // warmup 预卷：默认填 capacity-1 槽位；空槽流水线模式填满全部 capacity 槽位。
  const std::size_t capacity = admission_.capacity();
  const std::size_t pre_roll =
      config_.warmup_fill_all ? capacity : (capacity > 0 ? capacity - 1 : 0);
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

void TokenPump::skip_to(TokenId index) noexcept {
  if (!running_ || index <= next_index_) {
    return;
  }
  dropped_ += static_cast<std::size_t>(index - next_index_);
  next_index_ = index;
}

void TokenPump::resume() noexcept {
  if (started_) {
    running_ = true;
  }
}

void TokenPump::stop() noexcept { running_ = false; }

VideoToken TokenPump::make_token() const {
  VideoToken token;
  token.context.id = next_index_;
  token.context.epoch = config_.epoch;
  token.timeline_ts = clock_.timestamp(next_index_);
  token.context.speed = config_.speed;
  token.context.output_kind = config_.output_kind;
  token.active_tracks = config_.active_tracks;

  // 控制面已给出时间线视图：逐轨解析 clip，并把活动轨道收窄到真正有素材的轨道。
  // 空列表在 clip_plan 下表示「此刻没有任何轨道有素材」，不再是「全部轨道」。
  if (config_.clip_resolver) {
    token.clip_plan = true;
    token.clips = config_.clip_resolver(token.timeline_ts);
    token.active_tracks.clear();
    for (const ClipRequest& request : token.clips) {
      if (std::find(token.active_tracks.begin(), token.active_tracks.end(), request.track) ==
          token.active_tracks.end()) {
        token.active_tracks.push_back(request.track);
      }
    }
  }

  if (config_.deadline_budget.count() < 0) {
    // 负预算：不设截止时间。汇点按 deadline 为空判定为永不迟到。
    token.context.deadline = {};
  } else {
    const std::chrono::nanoseconds budget =
        config_.deadline_budget.count() > 0 ? config_.deadline_budget : clock_.frame_interval();
    token.context.deadline = std::chrono::steady_clock::now() + budget;
  }
  token.context.cancel = config_.cancel;
  token.context.clock = config_.media_clock;
  token.context.late_drop_threshold = config_.late_drop_threshold;
  return token;
}

bool TokenPump::issue_one() {
  VideoToken token = make_token();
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
