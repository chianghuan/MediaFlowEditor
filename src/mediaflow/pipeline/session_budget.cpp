// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/session_budget.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

namespace mediaflow::pipeline {

namespace {

constexpr std::size_t kSessionClassCount = 4;

constexpr std::size_t class_index(SessionClass session_class) noexcept {
  return static_cast<std::size_t>(session_class);
}

}  // namespace

struct DecodeSessionBudget::Token {
  explicit Token(SessionClass value) : session_class(value) {}

  SessionClass session_class;
  std::atomic<bool> active{true};
};

struct DecodeSessionBudget::State {
  explicit State(std::size_t capacity_value) : capacity(capacity_value) {}

  std::size_t active() const noexcept {
    std::size_t total = 0;
    for (const std::size_t count : counts) {
      total += count;
    }
    return total;
  }

  std::mutex mutex;
  std::size_t capacity = 0;
  std::array<std::size_t, kSessionClassCount> counts{};
  std::vector<std::weak_ptr<Token>> prewarm_tokens;
};

void DecodeSessionBudget::revoke_prewarmed_locked(State& state) noexcept {
  for (const std::weak_ptr<Token>& weak : state.prewarm_tokens) {
    if (const std::shared_ptr<Token> token = weak.lock()) {
      token->active.store(false, std::memory_order_relaxed);
    }
  }
  state.prewarm_tokens.clear();
  state.counts[class_index(SessionClass::prewarm)] = 0;
}

DecodeSessionBudget::Lease::Lease(std::shared_ptr<State> state,
                                  std::shared_ptr<Token> token) noexcept
    : state_(std::move(state)), token_(std::move(token)) {}

DecodeSessionBudget::Lease::Lease(Lease&& other) noexcept
    : state_(std::move(other.state_)), token_(std::move(other.token_)) {}

DecodeSessionBudget::Lease& DecodeSessionBudget::Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
    release();
    state_ = std::move(other.state_);
    token_ = std::move(other.token_);
  }
  return *this;
}

DecodeSessionBudget::Lease::~Lease() { release(); }

bool DecodeSessionBudget::Lease::valid() const noexcept {
  return token_ != nullptr && token_->active.load(std::memory_order_relaxed);
}

SessionClass DecodeSessionBudget::Lease::session_class() const noexcept {
  if (!token_) {
    return SessionClass::prewarm;
  }
  return token_->session_class;
}

void DecodeSessionBudget::Lease::release() noexcept {
  if (!token_ || !token_->active.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  if (!state_) {
    return;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  std::size_t& count = state_->counts[class_index(token_->session_class)];
  if (count > 0) {
    --count;
  }
}

DecodeSessionBudget::DecodeSessionBudget(std::size_t capacity)
    : state_(std::make_shared<State>(capacity)) {}

std::size_t DecodeSessionBudget::capacity() const noexcept { return state_->capacity; }

DecodeSessionBudget::Watermarks DecodeSessionBudget::watermarks() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  Watermarks result;
  result.active = state_->active();
  result.prewarmed = state_->counts[class_index(SessionClass::prewarm)];
  result.budget = state_->capacity;
  return result;
}

core::Expected<DecodeSessionBudget::Lease> DecodeSessionBudget::acquire(
    SessionClass session_class, bool allow_overshoot) {
  std::lock_guard<std::mutex> lock(state_->mutex);

  const bool may_evict = session_class == SessionClass::overlap_transition ||
                         session_class == SessionClass::playback;
  if (state_->active() >= state_->capacity && may_evict &&
      state_->counts[class_index(SessionClass::prewarm)] > 0) {
    revoke_prewarmed_locked(*state_);
  }
  if (state_->active() >= state_->capacity && !(allow_overshoot && may_evict)) {
    return core::ErrorCode::no_slot;
  }

  ++state_->counts[class_index(session_class)];
  std::shared_ptr<Token> token = std::make_shared<Token>(session_class);
  if (session_class == SessionClass::prewarm) {
    state_->prewarm_tokens.push_back(token);
  }
  return Lease(state_, std::move(token));
}

bool DecodeSessionBudget::promote(Lease& lease, SessionClass target) noexcept {
  if (!lease.token_ || lease.state_ != state_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!lease.token_->active.load(std::memory_order_acquire)) {
    return false;
  }
  const SessionClass current = lease.token_->session_class;
  if (class_index(target) >= class_index(current)) {
    return false;
  }
  std::size_t& old_count = state_->counts[class_index(current)];
  if (old_count > 0) {
    --old_count;
  }
  ++state_->counts[class_index(target)];
  lease.token_->session_class = target;
  if (current == SessionClass::prewarm) {
    Token* raw = lease.token_.get();
    auto& tokens = state_->prewarm_tokens;
    tokens.erase(std::remove_if(tokens.begin(), tokens.end(),
                                [raw](const std::weak_ptr<Token>& weak) {
                                  const std::shared_ptr<Token> locked = weak.lock();
                                  return !locked || locked.get() == raw;
                                }),
                 tokens.end());
  }
  return true;
}

std::size_t DecodeSessionBudget::revoke_prewarmed() noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  const std::size_t revoked = state_->counts[class_index(SessionClass::prewarm)];
  revoke_prewarmed_locked(*state_);
  return revoked;
}

}  // namespace mediaflow::pipeline
