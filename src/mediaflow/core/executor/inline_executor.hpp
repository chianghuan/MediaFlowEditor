// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include "mediaflow/core/executor/executor.hpp"

namespace mediaflow::core {

// 内联执行器：post 直接 resume，不引入队列与线程跳转。
// 适用场景：单线程测试、已经确认在目标线程上的调用点。
class InlineExecutor final : public Executor {
 public:
  void post(std::coroutine_handle<> handle) override { handle.resume(); }

  bool is_current() const override { return true; }
};

}  // namespace mediaflow::core
