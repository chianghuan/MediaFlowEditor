// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/executor/local_serial_queue.hpp"

#include "thread_name.hpp"

#include <utility>

namespace mediaflow::core {

thread_local const LocalSerialQueue* LocalSerialQueue::current_ = nullptr;

LocalSerialQueue::LocalSerialQueue(std::string thread_name)
    : thread_([this, name = std::move(thread_name)]() mutable { run(std::move(name)); }) {}

LocalSerialQueue::~LocalSerialQueue() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void LocalSerialQueue::dispatch(std::function<void()> work) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return;
    }
    queue_.push_back(std::move(work));
  }
  cv_.notify_one();
}

bool LocalSerialQueue::is_current() const {
  return current_ == this;
}

std::size_t LocalSerialQueue::pending() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.size();
}

void LocalSerialQueue::run(std::string thread_name) {
  detail::set_current_thread_name(thread_name);
  current_ = this;

  for (;;) {
    std::function<void()> work;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;  // stopping_ 且已排空
      }
      work = std::move(queue_.front());
      queue_.pop_front();
    }
    // 不持锁执行；回调内再次 dispatch 只会排到下一轮，因此不会重入。
    work();
  }
}

}  // namespace mediaflow::core
