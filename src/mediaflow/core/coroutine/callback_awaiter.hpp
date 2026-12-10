// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <coroutine>
#include <mutex>

#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

// 一次性异步完成桥接（平台回调 → 协程）。
//
// 用法：
//   CallbackAwaiter callback{&stage_executor};
//   platform->start_async([&callback] { callback.complete(); });
//   co_await callback;
//
// 语义（design D11）：
// - complete() 可在任意线程调用，保证只生效一次；
// - 若声明了 resume_executor，等待者在该执行器上恢复，而不是在平台回调线程上恢复；
// - complete() 早于 co_await 时不会挂起，await_suspend 返回 false 立即继续。
class CallbackAwaiter {
 public:
  explicit CallbackAwaiter(Executor* resume_executor = nullptr) noexcept
      : resume_executor_(resume_executor) {}

  CallbackAwaiter(const CallbackAwaiter&) = delete;
  CallbackAwaiter& operator=(const CallbackAwaiter&) = delete;

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (completed_) {
      return false;  // 已完成：不挂起
    }
    awaiting_ = awaiting;
    return true;
  }

  void await_resume() const noexcept {}

  // 平台回调线程调用。
  void complete() noexcept {
    std::coroutine_handle<> awaiting{};
    Executor* executor = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (completed_) {
        return;
      }
      completed_ = true;
      awaiting = awaiting_;
      awaiting_ = nullptr;
      executor = resume_executor_;
    }

    if (!awaiting) {
      return;  // 尚未挂起：await_suspend 会看到 completed_ 而不挂起
    }

    if (executor != nullptr && !executor->is_current()) {
      executor->post(awaiting);
      return;
    }
    awaiting.resume();
  }

  bool completed() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return completed_;
  }

 private:
  mutable std::mutex mutex_;
  std::coroutine_handle<> awaiting_{};
  Executor* resume_executor_ = nullptr;
  bool completed_ = false;
};

}  // namespace mediaflow::core
