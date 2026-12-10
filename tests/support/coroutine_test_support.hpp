// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 测试用协程桥接：把一个 Task 投递到指定执行器上驱动，并在调用线程同步等待结果。
// 生产环境不使用这些工具——真实运行时由 TokenPump / 平台回调驱动。

#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::test {

struct WaitStateBase {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
};

template <class T>
struct WaitState : WaitStateBase {
  std::optional<T> value;
};

template <>
struct WaitState<void> : WaitStateBase {};

template <class T>
core::detail::SpawnedCoroutine drive(std::shared_ptr<WaitState<T>> state, core::Executor& executor,
                                      core::Task<T> task) {
  co_await core::schedule_on(executor);

  if constexpr (std::is_void_v<T>) {
    co_await std::move(task);
  } else {
    state->value.emplace(co_await std::move(task));
  }

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->done = true;
  }
  state->cv.notify_all();
}

template <class T>
T wait_on(core::Executor& executor, core::Task<T> task) {
  auto state = std::make_shared<WaitState<T>>();

  core::detail::SpawnedCoroutine driver = drive(state, executor, std::move(task));
  (void)driver;

  std::unique_lock<std::mutex> lock(state->mutex);
  state->cv.wait(lock, [&state] { return state->done; });

  if constexpr (std::is_void_v<T>) {
    return;
  } else {
    return std::move(*state->value);
  }
}

}  // namespace mediaflow::test
