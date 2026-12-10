// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <condition_variable>
#include <cstddef>
#include <coroutine>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

// 线程池执行器：多个工作线程共享一条任务队列。
//
// 约束：
// 1. 同一个协程帧只能被投递一次（由调用方保证）。
// 2. 关停时先拒绝新任务的并发入队，已入队的任务仍会被排空执行。
// 3. 关停后再次 post 的任务在调用线程上内联执行，避免协程帧无人销毁而泄漏。
class ThreadPoolExecutor final : public Executor {
 public:
  // 名称在线程执行业务任务前写入 OS，供平台调试器显示。
  // 单线程使用原名，多线程追加 -0/-1 等序号；空名称保留系统默认名。
  // Stage 专用线程可传 (1, "demuxerThread")，再把该执行器交给其 strand。
  explicit ThreadPoolExecutor(std::size_t thread_count = default_thread_count(),
                              std::string thread_name = "mediaflow");

  ~ThreadPoolExecutor() override;

  ThreadPoolExecutor(const ThreadPoolExecutor&) = delete;
  ThreadPoolExecutor& operator=(const ThreadPoolExecutor&) = delete;

  void post(std::coroutine_handle<> handle) override;

  bool is_current() const override;

  std::size_t thread_count() const noexcept { return workers_.size(); }

  static std::size_t default_thread_count() noexcept;

 private:
  void run(std::string thread_name);

  static thread_local ThreadPoolExecutor* current_thread_pool_;

  std::mutex mutex_;
  std::condition_variable work_available_;
  std::deque<std::coroutine_handle<>> queue_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace mediaflow::core
