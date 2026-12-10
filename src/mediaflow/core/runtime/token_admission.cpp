// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/token_admission.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {

struct TokenAdmission::State {
  struct Entry {
    bool occupied = false;
    std::uint64_t generation = 0;
    TokenId token_id = 0;
    std::uint64_t epoch = 0;
  };

  std::mutex mutex;
  std::condition_variable cv;
  std::vector<Entry> slots;
  std::size_t in_flight = 0;
  std::uint64_t next_generation = 1;
  std::size_t invalidated_total = 0;
  bool closed = false;
};

TokenAdmission::Slot::Slot(Lease lease, TraceContext trace) noexcept
    : lease_(std::move(lease)), trace_(trace) {}

TokenAdmission::Slot::Slot(Slot&& other) noexcept
    : lease_(std::move(other.lease_)), trace_(other.trace_) {
  other.lease_.reset();
  other.trace_ = TraceContext{};
}

TokenAdmission::Slot& TokenAdmission::Slot::operator=(Slot&& other) noexcept {
  if (this != &other) {
    release();
    lease_ = std::move(other.lease_);
    trace_ = other.trace_;
    other.lease_.reset();
    other.trace_ = TraceContext{};
  }
  return *this;
}

TokenAdmission::Slot::~Slot() { release(); }

void TokenAdmission::Slot::release() noexcept {
  if (!lease_.has_value()) {
    return;
  }

  const Lease lease = std::move(*lease_);
  lease_.reset();

  bool released = false;
  {
    std::lock_guard<std::mutex> lock(lease.state->mutex);
    // generation 防止 epoch 批量失效或槽位复用后旧 guard 二次归还。
    State::Entry& entry = lease.state->slots[lease.index];
    if (entry.occupied && entry.generation == lease.generation) {
      entry.occupied = false;
      entry.token_id = 0;
      entry.epoch = 0;
      if (lease.state->in_flight > 0) {
        --lease.state->in_flight;
      }
      released = true;
    }
  }
  if (released) {
    lease.state->cv.notify_all();
  }
}

bool TokenAdmission::Slot::owns_slot() const noexcept {
  if (!lease_.has_value()) {
    return false;
  }
  const Lease& lease = *lease_;
  std::lock_guard<std::mutex> lock(lease.state->mutex);
  const State::Entry& entry = lease.state->slots[lease.index];
  return entry.occupied && entry.generation == lease.generation;
}

bool TokenAdmission::Slot::cancelled() const noexcept {
  return lease_.has_value() && !owns_slot();
}

TokenAdmission::TokenAdmission(std::size_t capacity) : state_(std::make_shared<State>()) {
  state_->slots.resize(capacity);
}

TokenAdmission::~TokenAdmission() = default;

std::size_t TokenAdmission::capacity() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->slots.size();
}

std::size_t TokenAdmission::in_flight() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->in_flight;
}

std::size_t TokenAdmission::available() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->slots.size() - state_->in_flight;
}

Expected<TokenAdmission::Slot> TokenAdmission::try_acquire(const VideoToken& token) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->closed) {
    return ErrorCode::shutting_down;
  }

  for (std::size_t index = 0; index < state_->slots.size(); ++index) {
    State::Entry& entry = state_->slots[index];
    if (entry.occupied) {
      continue;
    }

    const std::uint64_t generation = state_->next_generation++;
    entry.occupied = true;
    entry.generation = generation;
    entry.token_id = token.context.id;
    entry.epoch = token.context.epoch;
    ++state_->in_flight;

    return Slot(Slot::Lease{state_, index, generation},
                TraceContext::from_context(token.context));
  }

  return ErrorCode::no_slot;
}

Expected<TokenAdmission::Slot> TokenAdmission::acquire(const VideoToken& token,
                                                       std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(state_->mutex);
  const auto has_free_slot = [this] {
    return std::any_of(state_->slots.begin(), state_->slots.end(),
                       [](const State::Entry& entry) { return !entry.occupied; });
  };

  if (state_->closed) {
    return ErrorCode::shutting_down;
  }

  if (!state_->cv.wait_for(lock, timeout,
                           [this, &has_free_slot] { return state_->closed || has_free_slot(); })) {
    return ErrorCode::timeout;
  }

  if (state_->closed) {
    return ErrorCode::shutting_down;
  }

  for (std::size_t index = 0; index < state_->slots.size(); ++index) {
    State::Entry& entry = state_->slots[index];
    if (entry.occupied) {
      continue;
    }

    const std::uint64_t generation = state_->next_generation++;
    entry.occupied = true;
    entry.generation = generation;
    entry.token_id = token.context.id;
    entry.epoch = token.context.epoch;
    ++state_->in_flight;

    return Slot(Slot::Lease{state_, index, generation},
                TraceContext::from_context(token.context));
  }

  // wait_for 的谓词保证走到这里时一定有空槽，仅作防御。
  return ErrorCode::no_slot;
}

void TokenAdmission::close() noexcept {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->closed = true;
  }
  state_->cv.notify_all();
}

bool TokenAdmission::closed() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->closed;
}

std::size_t TokenAdmission::invalidate_epochs_before(std::uint64_t epoch) noexcept {
  std::size_t invalidated = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (State::Entry& entry : state_->slots) {
      if (entry.occupied && entry.epoch < epoch) {
        entry.occupied = false;
        entry.token_id = 0;
        entry.epoch = 0;
        ++invalidated;
      }
    }
    if (invalidated > 0) {
      state_->in_flight -= invalidated;
      state_->invalidated_total += invalidated;
    }
  }
  if (invalidated > 0) {
    state_->cv.notify_all();
  }
  return invalidated;
}

bool TokenAdmission::wait_for_drain(std::chrono::milliseconds timeout) noexcept {
  std::unique_lock<std::mutex> lock(state_->mutex);
  return state_->cv.wait_for(lock, timeout, [this] { return state_->in_flight == 0; });
}

std::size_t TokenAdmission::epoch_invalidated_total() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->invalidated_total;
}

}  // namespace mediaflow::core
