// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 定时器执行器：按截止时间调度"把某个协程句柄投递到底层执行器"。
//
// 语义：
// - 时间基准为 steady_clock（单调，不受系统时间调整影响）；
// - 到期后只做一次投递（base.post），从不在定时器线程上恢复协程，
//   因此节点状态仍归属其 strand（design D11/D15）；
// - 同截止时间按投递顺序触发（sequence 保证 FIFO）；
// - cancel() 对"尚未到期"的定时器保证不触发；已经到期正在投递的按触发处理；
// - 等待者被销毁时其 Awaiter 一并销毁，Handle 析构自动取消，不会恢复已释放的帧。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

namespace detail {

struct TimerEntry {
  std::chrono::steady_clock::time_point deadline{};
  std::uint64_t sequence = 0;
  std::coroutine_handle<> handle{};
  std::function<void()> callback{};
  std::atomic<bool> cancelled{false};
};

struct TimerItem {
  std::chrono::steady_clock::time_point deadline{};
  std::uint64_t sequence = 0;
  std::shared_ptr<TimerEntry> entry;

  bool operator>(const TimerItem& other) const noexcept {
    if (deadline != other.deadline) {
      return deadline > other.deadline;
    }
    return sequence > other.sequence;
  }
};

}  // namespace detail

class TimerExecutor final : public Executor {
 public:
  // 可取消句柄：移动语义 + RAII，析构即取消。
  class Handle {
   public:
    Handle() noexcept = default;

    explicit Handle(std::shared_ptr<detail::TimerEntry> entry) noexcept
        : entry_(std::move(entry)) {}

    Handle(Handle&& other) noexcept = default;

    Handle& operator=(Handle&& other) noexcept {
      if (this != &other) {
        cancel();
        entry_ = std::move(other.entry_);
      }
      return *this;
    }

    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    ~Handle() { cancel(); }

    void cancel() noexcept {
      if (entry_) {
        entry_->cancelled.store(true, std::memory_order_release);
        entry_.reset();
      }
    }

    bool valid() const noexcept { return static_cast<bool>(entry_); }

   private:
    std::shared_ptr<detail::TimerEntry> entry_;
  };

  // co_await timer.sleep_for(...) / sleep_until(...)
  class Awaiter {
   public:
    Awaiter(TimerExecutor& timer, std::chrono::steady_clock::time_point deadline) noexcept
        : timer_(timer), deadline_(deadline) {}

    bool await_ready() const noexcept { return std::chrono::steady_clock::now() >= deadline_; }

    void await_suspend(std::coroutine_handle<> awaiting) {
      handle_ = timer_.post_after(deadline_ - std::chrono::steady_clock::now(), awaiting);
    }

    void await_resume() const noexcept {}

    void cancel() noexcept { handle_.cancel(); }

   private:
    TimerExecutor& timer_;
    std::chrono::steady_clock::time_point deadline_;
    Handle handle_;
  };

  // thread_name 是定时器私有线程在平台调试器中的名称；空名称保留系统默认名。
  explicit TimerExecutor(Executor& base, std::string thread_name = "timerThread");

  TimerExecutor(const TimerExecutor&) = delete;
  TimerExecutor& operator=(const TimerExecutor&) = delete;

  ~TimerExecutor() override;

  void post(std::coroutine_handle<> handle) override;

  bool is_current() const override;

  // 在 delay 之后把 handle 投递到 base；返回可取消句柄。
  Handle post_after(std::chrono::nanoseconds delay, std::coroutine_handle<> handle);

  // 在 delay 之后把 callback 投递到 base 上执行；取消时安全丢弃回调且不泄漏协程帧。
  Handle schedule_after(std::chrono::nanoseconds delay, std::function<void()> callback);

  Awaiter sleep_for(std::chrono::nanoseconds delay);

  Awaiter sleep_until(std::chrono::steady_clock::time_point deadline);

 private:
  void run(std::string thread_name);

  Executor& base_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::priority_queue<detail::TimerItem, std::vector<detail::TimerItem>, std::greater<>>
      heap_;
  std::uint64_t sequence_ = 0;
  bool stopping_ = false;
  std::thread thread_;
};

}  // namespace mediaflow::core
