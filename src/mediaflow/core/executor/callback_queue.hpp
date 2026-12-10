// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <functional>

namespace mediaflow::core {

// 平台串行队列抽象：对应 VideoToolbox callback queue、MediaCodec Handler 线程、
// GCD serial queue 等。只承诺"同一队列上的回调不并发、按投递顺序执行"，
// 不承诺线程亲和（同一队列可能在底层线程池的不同线程上执行）。
class CallbackQueue {
 public:
  CallbackQueue() = default;
  CallbackQueue(const CallbackQueue&) = delete;
  CallbackQueue& operator=(const CallbackQueue&) = delete;

  virtual ~CallbackQueue() = default;

  virtual void dispatch(std::function<void()> work) = 0;

  // 当前线程是否正在该队列上执行回调。
  virtual bool is_current() const = 0;
};

}  // namespace mediaflow::core
