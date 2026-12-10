// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// when_all：并发等待一组同类型 Task，按原始顺序返回结果。
//
// 语义：
// 1. 所有子任务同时启动，先完成的不等待后完成的。
// 2. 结果按传入顺序排列，与完成顺序无关（确定性要求）。
// 3. 任一子任务失败由该子任务内部表达（错误码/expected），when_all 不吞结果。
// 4. 恢复父协程的责任唯一：要么父协程在 await_suspend 内自行恢复，
//    要么由最后一个完成的子任务触发一次（直接对称转移，或投递到父协程执行器）。

#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

namespace detail {

struct ResumeHandle {
  std::coroutine_handle<> handle{};

  bool await_ready() const noexcept { return !handle; }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<>) const noexcept {
    return handle ? handle : std::noop_coroutine();
  }

  void await_resume() const noexcept {}
};

template <class T>
class WhenAllState {
 public:
  WhenAllState(std::size_t count, std::coroutine_handle<> continuation,
               Executor* continuation_executor) noexcept
      : remaining_(count),
        continuation_(continuation),
        continuation_executor_(continuation_executor),
        results_(count) {}

  // 子任务完成；返回需要恢复的父协程，启动阶段或已投递时返回空。
  std::coroutine_handle<> complete(std::size_t index, T&& value) {
    std::coroutine_handle<> resume{};
    Executor* executor = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      results_[index].emplace(std::move(value));
      if (--remaining_ == 0 && !starting_) {
        resume = continuation_;
        executor = continuation_executor_;
      }
    }

    if (resume && executor != nullptr && !executor->is_current()) {
      executor->post(resume);
      return {};
    }
    return resume;
  }

  // 启动阶段结束；返回 true 表示全部子任务已同步完成，由父协程自行恢复。
  bool finish_starting() {
    std::lock_guard<std::mutex> lock(mutex_);
    starting_ = false;
    return remaining_ == 0;
  }

  std::vector<T> take_results() {
    std::vector<T> results;
    results.reserve(results_.size());
    for (auto& slot : results_) {
      results.push_back(std::move(*slot));
    }
    return results;
  }

 private:
  std::mutex mutex_;
  std::size_t remaining_;
  bool starting_ = true;
  std::coroutine_handle<> continuation_;
  Executor* continuation_executor_;
  std::vector<std::optional<T>> results_;
};

template <class T>
SpawnedCoroutine run_child(std::shared_ptr<WhenAllState<T>> state, std::size_t index, Task<T> task) {
  T value = co_await std::move(task);
  co_await ResumeHandle{state->complete(index, std::move(value))};
}

}  // namespace detail

template <class T>
class WhenAllAwaiter {
 public:
  explicit WhenAllAwaiter(std::vector<Task<T>> tasks,
                          Executor* continuation_executor = nullptr) noexcept
      : tasks_(std::move(tasks)), continuation_executor_(continuation_executor) {}

  bool await_ready() const noexcept { return tasks_.empty(); }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> parent) {
    state_ = std::make_shared<detail::WhenAllState<T>>(tasks_.size(), parent,
                                                       continuation_executor_);
    for (std::size_t index = 0; index < tasks_.size(); ++index) {
      detail::SpawnedCoroutine runner =
          detail::run_child(state_, index, std::move(tasks_[index]));
      (void)runner;
    }
    if (state_->finish_starting()) {
      return parent;
    }
    return std::noop_coroutine();
  }

  std::vector<T> await_resume() {
    if (!state_) {
      return {};
    }
    return state_->take_results();
  }

 private:
  std::vector<Task<T>> tasks_;
  Executor* continuation_executor_;
  std::shared_ptr<detail::WhenAllState<T>> state_;
};

template <class T>
Task<std::vector<T>> when_all(std::vector<Task<T>> tasks) {
  std::vector<T> results = co_await WhenAllAwaiter<T>{std::move(tasks)};
  co_return results;
}

// 与 when_all 相同，但声明"全部完成后在 executor 上恢复我"，
// 用于父协程状态归属于某个 strand 的场景。
template <class T>
Task<std::vector<T>> when_all_on(Executor& executor, std::vector<Task<T>> tasks) {
  std::vector<T> results = co_await WhenAllAwaiter<T>{std::move(tasks), &executor};
  co_return results;
}

}  // namespace mediaflow::core
