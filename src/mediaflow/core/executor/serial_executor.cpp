// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/executor/serial_executor.hpp"

#include <exception>
#include <utility>

namespace mediaflow::core {

namespace {

// 只用来"被投递"的协程：初始挂起，被底层执行器 resume 时执行 drain，
// 结束时自毁（final_suspend = suspend_never），不需要外部持有句柄。
struct DrainCoroutine {
  struct promise_type {
    std::shared_ptr<detail::SerialExecutorState> state;

    DrainCoroutine get_return_object() noexcept {
      return DrainCoroutine{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_always initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept { std::terminate(); }
  };

  std::coroutine_handle<promise_type> handle;
};

// 逐个取出并恢复，直到队列为空；期间保持 scheduled 为 true，
// 使新投递的任务合并到本轮 drain，不会并发开第二条 drain。
void drain(detail::SerialExecutorState& state) {
  for (;;) {
    std::coroutine_handle<> handle;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      if (state.queue.empty()) {
        state.scheduled = false;
        return;
      }
      handle = state.queue.front();
      state.queue.pop_front();
    }
    handle.resume();
  }
}

DrainCoroutine drain_job(std::shared_ptr<detail::SerialExecutorState> state) {
  const detail::SerialExecutorState* previous = detail::current_strand;
  detail::current_strand = state.get();
  drain(*state);
  detail::current_strand = previous;
  co_return;
}

}  // namespace

SerialExecutor::SerialExecutor(Executor& base) noexcept
    : base_(base), state_(std::make_shared<detail::SerialExecutorState>()) {}

void SerialExecutor::post(std::coroutine_handle<> handle) {
  bool needs_schedule = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->queue.push_back(handle);
    if (!state_->scheduled) {
      state_->scheduled = true;
      needs_schedule = true;
    }
  }

  if (!needs_schedule) {
    return;
  }

  DrainCoroutine job = drain_job(state_);
  base_.post(job.handle);
}

bool SerialExecutor::is_current() const {
  return detail::current_strand == state_.get();
}

}  // namespace mediaflow::core
