// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/executor/timer_executor.hpp"

#include "thread_name.hpp"

#include <exception>
#include <utility>

namespace mediaflow::core {
namespace {

// 仅在回调到期未取消时创建的自毁协程，把普通回调投递到底层 Executor 执行。
struct CallbackJob {
  struct promise_type {
    CallbackJob get_return_object() noexcept {
      return CallbackJob{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { std::terminate(); }
  };

  std::coroutine_handle<promise_type> handle;
};

CallbackJob make_callback_job(std::function<void()> callback) {
  if (callback) {
    callback();
  }
  co_return;
}

}  // namespace

TimerExecutor::TimerExecutor(Executor& base, std::string thread_name)
    : base_(base),
      thread_([this, name = std::move(thread_name)]() mutable { run(std::move(name)); }) {}

TimerExecutor::~TimerExecutor() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void TimerExecutor::post(std::coroutine_handle<> handle) {
  base_.post(handle);
}

bool TimerExecutor::is_current() const {
  return base_.is_current();
}

TimerExecutor::Handle TimerExecutor::post_after(std::chrono::nanoseconds delay,
                                                std::coroutine_handle<> handle) {
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }

  auto entry = std::make_shared<detail::TimerEntry>();
  entry->deadline = std::chrono::steady_clock::now() + delay;
  entry->handle = handle;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      // 已关停：立即投递，避免协程永远得不到恢复。
      base_.post(handle);
      return {};
    }
    entry->sequence = ++sequence_;
    heap_.push(detail::TimerItem{entry->deadline, entry->sequence, entry});
  }
  cv_.notify_one();

  return Handle{std::move(entry)};
}

TimerExecutor::Handle TimerExecutor::schedule_after(std::chrono::nanoseconds delay,
                                                    std::function<void()> callback) {
  if (!callback) {
    return {};
  }
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }

  auto entry = std::make_shared<detail::TimerEntry>();
  entry->deadline = std::chrono::steady_clock::now() + delay;
  entry->callback = std::move(callback);

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return {};
    }
    entry->sequence = ++sequence_;
    heap_.push(detail::TimerItem{entry->deadline, entry->sequence, entry});
  }
  cv_.notify_one();

  return Handle{std::move(entry)};
}

TimerExecutor::Awaiter TimerExecutor::sleep_for(std::chrono::nanoseconds delay) {
  if (delay < std::chrono::nanoseconds::zero()) {
    delay = std::chrono::nanoseconds::zero();
  }
  return Awaiter{*this, std::chrono::steady_clock::now() + delay};
}

TimerExecutor::Awaiter TimerExecutor::sleep_until(
    std::chrono::steady_clock::time_point deadline) {
  return Awaiter{*this, deadline};
}

void TimerExecutor::run(std::string thread_name) {
  detail::set_current_thread_name(thread_name);
  std::unique_lock<std::mutex> lock(mutex_);

  for (;;) {
    if (stopping_) {
      return;
    }
    if (heap_.empty()) {
      cv_.wait(lock);
      continue;
    }

    const detail::TimerItem item = heap_.top();
    if (item.entry->cancelled.load(std::memory_order_acquire)) {
      heap_.pop();
      continue;
    }

    const auto now = std::chrono::steady_clock::now();
    if (item.deadline > now) {
      cv_.wait_until(lock, item.deadline);
      continue;
    }

    heap_.pop();
    if (item.entry->cancelled.load(std::memory_order_acquire)) {
      continue;
    }
    std::coroutine_handle<> handle = item.entry->handle;
    std::function<void()> callback = std::move(item.entry->callback);
    lock.unlock();
    // 只在底层执行器上恢复，保证节点状态归属不变。
    if (callback) {
      CallbackJob job = make_callback_job(std::move(callback));
      base_.post(job.handle);
    } else if (handle) {
      base_.post(handle);
    }
    lock.lock();
  }
}

}  // namespace mediaflow::core
