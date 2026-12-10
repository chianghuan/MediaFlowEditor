// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/stage_result.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

template <class TokenT, class Result>
class BasicStage {
 public:
  BasicStage(std::string_view name, Executor& executor) : name_(name), executor_(executor) {}
  virtual ~BasicStage() = default;

  BasicStage(const BasicStage&) = delete;
  BasicStage& operator=(const BasicStage&) = delete;

  Task<Result> execute(const TokenT& token) {
    if (token.context.cancelled()) {
      co_return Result::cancelled();
    }

    co_await schedule_on(executor_);
    if (token.context.cancelled()) {
      co_return Result::cancelled();
    }

    PhaseTimer wall(metrics_);
    Result result = co_await await_on(executor_, on_execute(token));
    wall.record(WaitPhase::wall, name_, token.context);
    if (token.context.cancelled()) {
      co_return Result::cancelled();
    }
    co_return result;
  }

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }
  const std::vector<BasicStage*>& inputs() const noexcept { return inputs_; }

  void set_metrics(const Metrics* metrics) noexcept { metrics_ = metrics; }
  const Metrics* metrics() const noexcept { return metrics_; }

 protected:
  Task<Result> execute_input(std::size_t index, const TokenT& token) {
    PhaseTimer upstream(metrics_);
    Result result = co_await await_on(executor_, inputs_[index]->execute(token));
    upstream.record(WaitPhase::upstream, name_, token.context);
    if (token.context.cancelled()) {
      co_return Result::cancelled();
    }
    co_return result;
  }

  virtual Task<Result> on_execute(const TokenT& token) = 0;

 private:
  template <class OtherToken, class OtherResult>
  friend class BasicFlow;

  void add_input(BasicStage& input) { inputs_.push_back(&input); }

  std::string name_;
  Executor& executor_;
  std::vector<BasicStage*> inputs_;
  const Metrics* metrics_ = nullptr;
};

}  // namespace mediaflow::core
