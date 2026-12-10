// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/lifecycle.hpp"

#include <utility>

#include "mediaflow/core/runtime/token_admission.hpp"

namespace mediaflow::core {

std::string_view lifecycle_state_name(LifecycleState state) noexcept {
  switch (state) {
    case LifecycleState::created:
      return "created";
    case LifecycleState::preparing:
      return "preparing";
    case LifecycleState::ready:
      return "ready";
    case LifecycleState::shutting_down:
      return "shutting_down";
    case LifecycleState::stopped:
      return "stopped";
  }
  return "unknown";
}

ModuleLifecycle::ModuleLifecycle(TokenAdmission& admission,
                                 std::chrono::milliseconds drain_timeout)
    : admission_(admission), drain_timeout_(drain_timeout) {}

Status ModuleLifecycle::prepare() {
  std::unique_lock<std::mutex> lock(mutex_);

  if (state_ == LifecycleState::preparing) {
    cv_.wait(lock, [this] { return state_ != LifecycleState::preparing; });
    if (state_ == LifecycleState::shutting_down || state_ == LifecycleState::stopped) {
      return ErrorCode::shutting_down;
    }
    return prepared_ ? Status{} : Status(prepare_error_);
  }

  if (state_ == LifecycleState::ready) {
    return admission_.closed() ? Status(ErrorCode::shutting_down) : Status{};
  }
  if (state_ == LifecycleState::shutting_down || state_ == LifecycleState::stopped) {
    return ErrorCode::shutting_down;
  }
  if (admission_.closed()) {
    // 关停已开始（可能停留在可重试的 created 状态），不再接受预热。
    return ErrorCode::shutting_down;
  }

  state_ = LifecycleState::preparing;
  prepare_error_ = ErrorCode::none;
  const std::vector<LifecycleParticipant*> participants = participants_;
  lock.unlock();

  ErrorCode error = ErrorCode::none;
  std::size_t prepared_count = 0;
  for (LifecycleParticipant* participant : participants) {
    const Status status = participant->prepare();
    if (!status.ok()) {
      error = status.error();
      break;
    }
    ++prepared_count;
  }

  if (error != ErrorCode::none) {
    // 回滚已成功的预热，避免半初始化状态。
    for (std::size_t index = prepared_count; index > 0; --index) {
      participants[index - 1]->shutdown();
    }
  }

  lock.lock();
  prepare_error_ = error;
  prepared_ = error == ErrorCode::none;
  state_ = prepared_ ? LifecycleState::ready : LifecycleState::created;
  lock.unlock();
  cv_.notify_all();

  return error == ErrorCode::none ? Status{} : Status(error);
}

Status ModuleLifecycle::shutdown() {
  std::unique_lock<std::mutex> lock(mutex_);

  // prepare 进行中时先等它结束，避免关停状态被 prepare 覆盖。
  if (state_ == LifecycleState::preparing) {
    cv_.wait(lock, [this] { return state_ != LifecycleState::preparing; });
  }

  if (state_ == LifecycleState::stopped) {
    return {};
  }
  if (state_ == LifecycleState::shutting_down) {
    cv_.wait(lock, [this] { return state_ != LifecycleState::shutting_down; });
    if (state_ == LifecycleState::stopped) {
      return {};
    }
    return Status(shutdown_error_);
  }

  const bool had_prepared = prepared_;
  const std::vector<LifecycleParticipant*> participants = participants_;
  state_ = LifecycleState::shutting_down;
  shutdown_error_ = ErrorCode::none;
  lock.unlock();

  // 1. 拒绝新任务：准入层不再发放 token。
  admission_.close();

  // 2. 排空在途任务并等待槽位归还。
  if (!admission_.wait_for_drain(drain_timeout_)) {
    lock.lock();
    state_ = LifecycleState::created;  // 可重试；准入保持关闭
    shutdown_error_ = ErrorCode::timeout;
    lock.unlock();
    cv_.notify_all();
    return ErrorCode::timeout;
  }

  // 3. 释放预热资源（与 prepare 相反的顺序）。
  if (had_prepared) {
    for (std::size_t index = participants.size(); index > 0; --index) {
      participants[index - 1]->shutdown();
    }
  }

  // 4. 按固定阶段回收执行器：strand -> 池 -> 平台队列。
  run_recycle_phase(RecyclePhase::strands);
  run_recycle_phase(RecyclePhase::pools);
  run_recycle_phase(RecyclePhase::platform_queues);

  lock.lock();
  prepared_ = false;
  state_ = LifecycleState::stopped;
  lock.unlock();
  cv_.notify_all();
  return {};
}

LifecycleState ModuleLifecycle::state() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

bool ModuleLifecycle::accepts_work() const noexcept {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != LifecycleState::ready) {
      return false;
    }
  }
  return !admission_.closed();
}

void ModuleLifecycle::add_participant(LifecycleParticipant& participant) {
  std::lock_guard<std::mutex> lock(mutex_);
  participants_.push_back(&participant);
}

void ModuleLifecycle::add_recycle_hook(RecyclePhase phase, std::function<void()> hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  recycle_hooks_[static_cast<std::size_t>(phase)].push_back(std::move(hook));
}

void ModuleLifecycle::run_recycle_phase(RecyclePhase phase) {
  std::vector<std::function<void()>> hooks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hooks.swap(recycle_hooks_[static_cast<std::size_t>(phase)]);
  }
  for (std::function<void()>& hook : hooks) {
    hook();
  }
}

}  // namespace mediaflow::core
