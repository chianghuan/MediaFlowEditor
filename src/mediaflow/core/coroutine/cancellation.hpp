// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 取消令牌：跨协程传递「本批次工作是否已作废」。
//
// 与 epoch 的关系：epoch 是传输层的权威状态（见 playback-clock 规格），
// CancellationToken 是同一语义在协程调用链上的传播载体，二者一一对应。
//
// 使用方式：
//   co_await token.when_cancelled();   // 已取消则立即返回，否则挂起到 cancel()
//   if (token.is_cancelled()) co_return ...;
// cancel() 可以发生在任意线程；等待者会在 cancel() 调用线程上被恢复，
// 因此调用方需保证节点状态归属（后续由 Executor/strand 承接）。

#include <coroutine>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace mediaflow::core {

class CancellationState;

class CancellationAwaiter {
 public:
  explicit CancellationAwaiter(std::shared_ptr<CancellationState> state) noexcept
      : state_(std::move(state)) {}

  bool await_ready() const noexcept;

  bool await_suspend(std::coroutine_handle<> handle);

  void await_resume() const noexcept {}

 private:
  std::shared_ptr<CancellationState> state_;
};

class CancellationState {
 public:
  bool is_cancelled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_;
  }

  // 返回 true 表示已挂起；false 表示期间已被取消，调用方应继续执行。
  bool add_waiter(std::coroutine_handle<> waiter) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_) {
      return false;
    }
    waiters_.push_back(waiter);
    return true;
  }

  void cancel() {
    std::vector<std::coroutine_handle<>> pending;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (cancelled_) {
        return;
      }
      cancelled_ = true;
      pending.swap(waiters_);
    }
    for (const auto& waiter : pending) {
      waiter.resume();
    }
  }

 private:
  mutable std::mutex mutex_;
  bool cancelled_ = false;
  std::vector<std::coroutine_handle<>> waiters_;
};

inline bool CancellationAwaiter::await_ready() const noexcept {
  return !state_ || state_->is_cancelled();
}

inline bool CancellationAwaiter::await_suspend(std::coroutine_handle<> handle) {
  return state_->add_waiter(handle);
}

class CancellationToken {
 public:
  CancellationToken() noexcept = default;

  bool is_cancelled() const noexcept { return state_ && state_->is_cancelled(); }

  bool valid() const noexcept { return static_cast<bool>(state_); }

  CancellationAwaiter when_cancelled() const noexcept { return CancellationAwaiter{state_}; }

 private:
  friend class CancellationSource;

  explicit CancellationToken(std::shared_ptr<CancellationState> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<CancellationState> state_;
};

class CancellationSource {
 public:
  CancellationSource() noexcept : state_(std::make_shared<CancellationState>()) {}

  CancellationSource(const CancellationSource&) = delete;
  CancellationSource& operator=(const CancellationSource&) = delete;

  CancellationToken token() const noexcept { return CancellationToken{state_}; }

  void cancel() noexcept { state_->cancel(); }

  bool is_cancelled() const noexcept { return state_->is_cancelled(); }

 private:
  std::shared_ptr<CancellationState> state_;
};

}  // namespace mediaflow::core
