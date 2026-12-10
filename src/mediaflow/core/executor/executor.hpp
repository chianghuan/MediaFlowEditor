// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Executor：协程的执行归属。
//
// C++20 协程没有 executor 概念，await_suspend 是唯一的挂接点，
// 因此执行器的职责只有两个：接住 handle、判断当前线程是否已在其上。

#include <coroutine>

namespace mediaflow::core {

class Executor {
 public:
  Executor() = default;
  Executor(const Executor&) = delete;
  Executor& operator=(const Executor&) = delete;

  virtual ~Executor() = default;

  // 投递一个待恢复的协程。实现必须保证它最终被 resume()，且不会在投递路径上重入。
  virtual void post(std::coroutine_handle<> handle) = 0;

  // 快速路径：当前线程是否已经在该执行器上，用于避免无谓的跨线程投递。
  virtual bool is_current() const = 0;
};

// co_await schedule_on(executor)：把当前协程切到目标执行器上继续执行。
class ScheduleAwaiter {
 public:
  explicit ScheduleAwaiter(Executor& executor) noexcept : executor_(executor) {}

  bool await_ready() const noexcept { return executor_.is_current(); }

  void await_suspend(std::coroutine_handle<> handle) { executor_.post(handle); }

  void await_resume() const noexcept {}

 private:
  Executor& executor_;
};

inline ScheduleAwaiter schedule_on(Executor& executor) noexcept {
  return ScheduleAwaiter{executor};
}

}  // namespace mediaflow::core
