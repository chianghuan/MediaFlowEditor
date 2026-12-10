// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// SerialExecutor（strand）：把任务串行化到一条逻辑队列上。
//
// 语义：
// 1. 同一个 strand 上的任务永不并发，且严格按投递顺序执行。
// 2. 多个 strand 共享同一个底层执行器（通常是线程池），彼此可并行。
// 3. strand 是阶段可变状态的所有者：状态只由该 strand 上的协程访问，
//    因此阶段内部不需要锁（design D15/D16）。

#include <coroutine>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>

#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

namespace detail {

// drain 任务通过 shared_ptr 持有该状态，因此 SerialExecutor 先于待执行任务
// 被销毁也不会悬空。
struct SerialExecutorState {
  std::mutex mutex;
  std::deque<std::coroutine_handle<>> queue;
  bool scheduled = false;
};

// 当前线程正在 drain 的 strand，供 is_current() 做内联快速路径判断。
inline thread_local const SerialExecutorState* current_strand = nullptr;

}  // namespace detail

class SerialExecutor final : public Executor {
 public:
  explicit SerialExecutor(Executor& base) noexcept;

  SerialExecutor(const SerialExecutor&) = delete;
  SerialExecutor& operator=(const SerialExecutor&) = delete;

  ~SerialExecutor() override = default;

  void post(std::coroutine_handle<> handle) override;

  bool is_current() const override;

  Executor& base() const noexcept { return base_; }

 private:
  Executor& base_;
  std::shared_ptr<detail::SerialExecutorState> state_;
};

}  // namespace mediaflow::core
