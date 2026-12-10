// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Task<T>：本工程的协程任务类型。
//
// 语义约定：
// 1. 惰性启动：创建 Task 不执行函数体，被 co_await 时才运行。
// 2. 单次消费：Task 只能被移动，co_await 后帧所有权转移给 awaiter。
// 3. 完成时默认对称转移回等待者；若等待者声明了执行器（await_on），
//    则跨线程完成时改为投递到该执行器，保证等待者状态回到其所属 strand。
// 4. 不允许异常穿越协程边界：unhandled_exception 直接 terminate，
//    失败通过错误码/expected 返回值表达。

#include <condition_variable>
#include <coroutine>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>

#include "mediaflow/core/coroutine/frame_allocator.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

namespace detail {

struct DetachedDispatch;

// sync_wait 等待者的同步原语；栈上构造，设入 promise，final_suspend 时 notify。
struct SyncWaiterBase {
  std::mutex mtx;
  std::condition_variable cv;
  bool done = false;

  void notify() noexcept {
    // 持锁执行 notify_all：防止 sync_wait 线程在解锁瞬间醒来返回并析构栈上 cv，
    // 导致本线程对已销毁的 condition_variable 执行 notify（macOS/libc++ 下报 EINVAL 或挂死）。
    std::lock_guard<std::mutex> lk(mtx);
    done = true;
    cv.notify_all();
  }
};

// 完成时把控制权交还给等待者；等待者为空时用 noop_coroutine 收尾。
template <class Promise>
struct TaskFinalAwaiter {
  bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) const noexcept {
    Promise& promise = handle.promise();

    // 同步等待者（sync_wait）独占顶层 Task：notify 后 sync_wait 线程会立即销毁协程帧，
    // 因此通知后绝不可再触碰 promise，直接返回 noop_coroutine。
    if (promise.sync_waiter_ != nullptr) {
      SyncWaiterBase* waiter = promise.sync_waiter_;
      waiter->notify();
      return std::noop_coroutine();
    }

    // 再处理协程等待者（co_await）
    std::coroutine_handle<> continuation = promise.continuation();
    if (!continuation) {
      return std::noop_coroutine();
    }

    // 等待者声明了执行器且当前不在其上：投递，避免在别人的线程上恢复，
    // 也避免在等待者的 await_suspend 尚未返回时恢复它。
    Executor* executor = promise.continuation_executor();
    if (executor != nullptr && !executor->is_current()) {
      executor->post(continuation);
      return std::noop_coroutine();
    }
    return continuation;
  }

  void await_resume() const noexcept {}
};

}  // namespace detail

template <class T>
class Task {
 public:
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

    Task get_return_object() noexcept {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_always initial_suspend() noexcept { return {}; }

    detail::TaskFinalAwaiter<promise_type> final_suspend() noexcept { return {}; }

    void return_value(T value) { value_.emplace(std::move(value)); }

    void unhandled_exception() noexcept { std::terminate(); }

    std::coroutine_handle<> continuation() const noexcept { return continuation_; }

    Executor* continuation_executor() const noexcept { return continuation_executor_; }

    void set_continuation(std::coroutine_handle<> handle, Executor* executor) noexcept {
      continuation_ = handle;
      continuation_executor_ = executor;
    }

    // sync_wait 专用：在 resume 之前设入，final_suspend 时 notify。
    void set_sync_waiter(detail::SyncWaiterBase* waiter) noexcept { sync_waiter_ = waiter; }

    // 取走结果；调用后协程帧仍由调用方负责销毁。
    T result() {
      T value = std::move(*value_);
      value_.reset();
      return value;
    }

    std::coroutine_handle<> continuation_{};
    Executor* continuation_executor_ = nullptr;
    detail::SyncWaiterBase* sync_waiter_ = nullptr;

   private:
    std::optional<T> value_{};
  };

  using handle_type = std::coroutine_handle<promise_type>;

  class Awaiter {
   public:
    explicit Awaiter(handle_type handle) noexcept : handle_(handle) {}

    Awaiter(Awaiter&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)), executor_(other.executor_) {}

    Awaiter(const Awaiter&) = delete;
    Awaiter& operator=(const Awaiter&) = delete;
    Awaiter& operator=(Awaiter&&) = delete;

    ~Awaiter() { destroy(); }

    // 声明"完成后请在这个执行器上恢复我"。
    Awaiter& set_continuation_executor(Executor& executor) noexcept {
      executor_ = &executor;
      return *this;
    }

    bool await_ready() const noexcept { return !handle_ || handle_.done(); }

    std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
      handle_.promise().set_continuation(awaiting, executor_);
      return handle_;
    }

    T await_resume() { return handle_.promise().result(); }

   private:
    void destroy() noexcept {
      if (handle_) {
        handle_.destroy();
        handle_ = nullptr;
      }
    }

    handle_type handle_{};
    Executor* executor_ = nullptr;
  };

  Task() noexcept = default;

  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      destroy();
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  ~Task() { destroy(); }

  Awaiter operator co_await() && noexcept { return Awaiter{std::exchange(handle_, nullptr)}; }

  bool valid() const noexcept { return static_cast<bool>(handle_); }

  // 交出协程帧所有权，供同步桥接等场景使用。
  handle_type release() noexcept { return std::exchange(handle_, nullptr); }

 private:
  explicit Task(handle_type handle) noexcept : handle_(handle) {}

  void destroy() noexcept {
    if (handle_) {
      handle_.destroy();
      handle_ = nullptr;
    }
  }

  handle_type handle_{};
};

template <>
class Task<void> {
 public:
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

    Task get_return_object() noexcept {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_always initial_suspend() noexcept { return {}; }

    detail::TaskFinalAwaiter<promise_type> final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() noexcept { std::terminate(); }

    std::coroutine_handle<> continuation() const noexcept { return continuation_; }

    Executor* continuation_executor() const noexcept { return continuation_executor_; }

    void set_continuation(std::coroutine_handle<> handle, Executor* executor) noexcept {
      continuation_ = handle;
      continuation_executor_ = executor;
    }

    // sync_wait 专用：在 resume 之前设入，final_suspend 时 notify。
    void set_sync_waiter(detail::SyncWaiterBase* waiter) noexcept { sync_waiter_ = waiter; }

    std::coroutine_handle<> continuation_{};
    Executor* continuation_executor_ = nullptr;
    detail::SyncWaiterBase* sync_waiter_ = nullptr;
  };

  using handle_type = std::coroutine_handle<promise_type>;

  class Awaiter {
   public:
    explicit Awaiter(handle_type handle) noexcept : handle_(handle) {}

    Awaiter(Awaiter&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)), executor_(other.executor_) {}

    Awaiter(const Awaiter&) = delete;
    Awaiter& operator=(const Awaiter&) = delete;
    Awaiter& operator=(Awaiter&&) = delete;

    ~Awaiter() { destroy(); }

    Awaiter& set_continuation_executor(Executor& executor) noexcept {
      executor_ = &executor;
      return *this;
    }

    bool await_ready() const noexcept { return !handle_ || handle_.done(); }

    std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
      handle_.promise().set_continuation(awaiting, executor_);
      return handle_;
    }

    void await_resume() const noexcept {}

   private:
    void destroy() noexcept {
      if (handle_) {
        handle_.destroy();
        handle_ = nullptr;
      }
    }

    handle_type handle_{};
    Executor* executor_ = nullptr;
  };

  Task() noexcept = default;

  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      destroy();
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  ~Task() { destroy(); }

  Awaiter operator co_await() && noexcept { return Awaiter{std::exchange(handle_, nullptr)}; }

  bool valid() const noexcept { return static_cast<bool>(handle_); }

  // 转成惰性自毁的调度单元；定义见 coroutine/detached.hpp。
  detail::DetachedDispatch to_dispatch() &&;

  handle_type release() noexcept { return std::exchange(handle_, nullptr); }

 private:
  explicit Task(handle_type handle) noexcept : handle_(handle) {}

  void destroy() noexcept {
    if (handle_) {
      handle_.destroy();
      handle_ = nullptr;
    }
  }

  handle_type handle_{};
};

// co_await await_on(executor, std::move(task))：
// 等待子任务，并声明"子任务完成后在本执行器上恢复我"。
template <class T>
typename Task<T>::Awaiter await_on(Executor& executor, Task<T>&& task) noexcept {
  typename Task<T>::Awaiter awaiter = std::move(task).operator co_await();
  awaiter.set_continuation_executor(executor);
  return awaiter;
}

}  // namespace mediaflow::core
