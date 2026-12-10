// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 无主协程：运行结束时自动销毁协程帧，无需调用方持有并销毁句柄。
// - SpawnedCoroutine/spawn：调用时立即启动。
// - DetachedDispatch/to_dispatch/dispatch_on：创建时保持挂起，投递到 Executor 后才启动。
// DetachedDispatch 的 handle 必须恰好投递一次，投递后不得 resume 或 destroy。

#include <coroutine>
#include <cstddef>
#include <exception>
#include <utility>

#include "mediaflow/core/coroutine/frame_allocator.hpp"
#include "mediaflow/core/coroutine/task.hpp"

namespace mediaflow::core::detail {

struct SpawnedCoroutine {
  struct promise_type {
    static void* operator new(std::size_t size) {
      return detail::allocate_coroutine_frame(size);
    }

    static void operator delete(void* memory) noexcept {
      detail::deallocate_coroutine_frame(memory);
    }

    static void operator delete(void* memory, std::size_t) noexcept {
      detail::deallocate_coroutine_frame(memory);
    }

    SpawnedCoroutine get_return_object() noexcept { return {}; }

    std::suspend_never initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept { std::terminate(); }
  };
};

struct DetachedDispatch {
  struct promise_type {
    static void* operator new(std::size_t size) {
      return detail::allocate_coroutine_frame(size);
    }

    static void operator delete(void* memory) noexcept {
      detail::deallocate_coroutine_frame(memory);
    }

    static void operator delete(void* memory, std::size_t) noexcept {
      detail::deallocate_coroutine_frame(memory);
    }

    DetachedDispatch get_return_object() noexcept {
      return DetachedDispatch{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_always initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept { std::terminate(); }
  };

  std::coroutine_handle<promise_type> handle;
};

inline DetachedDispatch make_detached_dispatch(Task<void> task) {
  co_await std::move(task);
}

}  // namespace mediaflow::core::detail

namespace mediaflow::core {

// 立即启动 task，并在其完成后自动销毁驱动帧与任务帧。
inline detail::SpawnedCoroutine spawn(Task<void> task) {
  co_await std::move(task);
}

inline detail::DetachedDispatch Task<void>::to_dispatch() && {
  return detail::make_detached_dispatch(std::move(*this));
}

// 把 task 交给 executor 驱动，任务与驱动帧在完成时自动销毁。
inline void dispatch_on(Executor& executor, Task<void> task) {
  auto detached = std::move(task).to_dispatch();
  executor.post(detached.handle);
}

}  // namespace mediaflow::core
