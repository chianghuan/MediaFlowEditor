// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "mediaflow/core/executor/callback_queue.hpp"

namespace mediaflow::core {

// host 侧可测的串行队列：单线程 + FIFO 队列。
//
// 语义与平台串行队列一致：
// - 回调严格按投递顺序执行；
// - 不重入：在回调内再次 dispatch 会排到本轮之后，而不是递归执行；
// - 析构时先排空已投递的回调，再回收线程。
class LocalSerialQueue final : public CallbackQueue {
 public:
  // thread_name 是队列私有线程在平台调试器中的名称；空名称保留系统默认名。
  LocalSerialQueue(std::string thread_name = "localQueue");

  LocalSerialQueue(const LocalSerialQueue&) = delete;
  LocalSerialQueue& operator=(const LocalSerialQueue&) = delete;

  ~LocalSerialQueue() override;

  void dispatch(std::function<void()> work) override;

  bool is_current() const override;

  // 仅测试用：当前待执行的回调数。
  std::size_t pending() const;

 private:
  void run(std::string thread_name);

  static thread_local const LocalSerialQueue* current_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::thread thread_;
};

}  // namespace mediaflow::core
