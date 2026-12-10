// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <coroutine>
#include <utility>

#include "mediaflow/core/executor/callback_queue.hpp"
#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

// 把平台串行队列包装成 Executor：post 的协程在该队列上恢复。
//
// 这样"平台解码回调"与"节点协程恢复"使用同一个调度入口：
// 平台后端只需要提供 CallbackQueue 适配器，核心不感知具体平台。
class PlatformQueueExecutor final : public Executor {
 public:
  explicit PlatformQueueExecutor(CallbackQueue& queue) noexcept : queue_(queue) {}

  void post(std::coroutine_handle<> handle) override {
    // 每次投递构造一个 std::function；平台回调频率远低于逐帧热路径，
    // 暂不做池化，若后续成为瓶颈再改成直接搬运句柄。
    queue_.dispatch([handle] { handle.resume(); });
  }

  bool is_current() const override { return queue_.is_current(); }

  CallbackQueue& queue() const noexcept { return queue_; }

 private:
  CallbackQueue& queue_;
};

}  // namespace mediaflow::core
