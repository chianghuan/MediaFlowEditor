// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

// 协程冒烟用例：验证 C++20 协程在当前工具链下可编译、可挂起、可恢复。
// 这里刻意手写一个最小协程类型，不依赖第 2 组将要实现的 Task<T> 运行时。

#include <coroutine>

#include "support/test_framework.hpp"

namespace {

struct SuspendOnce {
  std::coroutine_handle<>* suspended = nullptr;

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> handle) const noexcept {
    *suspended = handle;
  }

  void await_resume() const noexcept {}
};

struct SmokeTask {
  struct promise_type {
    SmokeTask get_return_object() noexcept {
      return SmokeTask{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::suspend_never initial_suspend() noexcept { return {}; }

    std::suspend_never final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

    void unhandled_exception() { std::terminate(); }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  handle_type handle;
};

SmokeTask step_twice(int& value, std::coroutine_handle<>& suspended) {
  ++value;
  co_await SuspendOnce{&suspended};
  ++value;
}

}  // namespace

TEST(CoroutineSmoke, SuspendsAndResumes) {
  int value = 0;
  std::coroutine_handle<> suspended{};

  step_twice(value, suspended);
  EXPECT_EQ(value, 1);
  ASSERT_TRUE(static_cast<bool>(suspended));

  suspended.resume();
  EXPECT_EQ(value, 2);
}
