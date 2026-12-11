// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// run_on：独立于图节点继承体系的协程执行治理组合子。
//
// 将原本绑定在 BasicStage::execute() 中的通用基础设施抽离为自由函数：
//   1. 切线程前第 1 道硬取消门（零开销短路）；
//   2. co_await schedule_on(executor)（已在目标执行器上时零开销直通）；
//   3. 排队醒来后第 2 道硬取消门；
//   4. PhaseTimer wall 耗时埋点（未挂载 metrics 时零时钟开销）；
//   5. co_await await_on(executor, fn())（内部异步飘线程后自动兜底拉回目标 strand）；
//   6. 出站前第 3 道硬取消门（防止旧代次结果泄露）。
//
// 适用对象：ClipDecoder、FrameGraphExecutor、PreviewSink/ExportSink::consume、以及 BasicStage。

#include <string_view>
#include <utility>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

// 注意：fn 必须按值传入（不可用万能引用 Fn&&），确保调用方传入的临时 lambda
// 被移动保存在协程帧内，避免协程挂起后悬垂引用。
template <class Result, class TokenT, class Fn>
Task<Result> run_on(Executor& executor, const TokenT& token, std::string_view metric_name,
                    const Metrics* metrics, Fn fn) {
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }

  co_await schedule_on(executor);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }

  PhaseTimer wall(metrics);
  Result result = co_await await_on(executor, fn());
  wall.record(WaitPhase::wall, metric_name, token.context);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  co_return result;
}

}  // namespace mediaflow::core
