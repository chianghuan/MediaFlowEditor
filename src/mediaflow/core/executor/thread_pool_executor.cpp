// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/executor/thread_pool_executor.hpp"

#include "thread_name.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {

thread_local ThreadPoolExecutor* ThreadPoolExecutor::current_thread_pool_ = nullptr;

std::size_t ThreadPoolExecutor::default_thread_count() noexcept {
  const unsigned hardware = std::thread::hardware_concurrency();
  if (hardware <= 1) {
    return 1;
  }
  return hardware - 1;
}

ThreadPoolExecutor::ThreadPoolExecutor(std::size_t thread_count, std::string thread_name) {
  thread_count = std::max<std::size_t>(1, thread_count);
  workers_.reserve(thread_count);
  for (std::size_t index = 0; index < thread_count; ++index) {
    std::string worker_name = thread_name;
    if (thread_count > 1 && !worker_name.empty()) {
      worker_name += "-" + std::to_string(index);
    }
    workers_.emplace_back([this, name = std::move(worker_name)]() mutable {
      run(std::move(name));
    });
  }
}

ThreadPoolExecutor::~ThreadPoolExecutor() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  work_available_.notify_all();
  for (auto& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
}

void ThreadPoolExecutor::post(std::coroutine_handle<> handle) {
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stopping_) {
      queue_.push_back(handle);
      accepted = true;
    }
  }
  if (accepted) {
    work_available_.notify_one();
  } else {
    // 已关停：内联执行，保证协程帧最终被销毁而不是无人接管。
    handle.resume();
  }
}

bool ThreadPoolExecutor::is_current() const {
  return current_thread_pool_ == this;
}

void ThreadPoolExecutor::run(std::string thread_name) {
  detail::set_current_thread_name(thread_name);
  current_thread_pool_ = this;
  for (;;) {
    std::coroutine_handle<> handle;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      work_available_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopping_) {
          break;
        }
        continue;
      }
      handle = queue_.front();
      queue_.pop_front();
    }
    handle.resume();
  }
  current_thread_pool_ = nullptr;
}

}  // namespace mediaflow::core
