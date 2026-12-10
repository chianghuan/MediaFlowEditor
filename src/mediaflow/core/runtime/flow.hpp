// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

enum class FlowError {
  none,
  unknown_stage,
  duplicate_input,
  cycle,
  no_output,
};

template <class TokenT, class Result>
class BasicFlowBuilder;

namespace detail {

template <class Stage>
bool depends_on(const Stage& start, const Stage& target) {
  std::vector<const Stage*> pending{&start};
  std::unordered_set<const Stage*> visited;

  while (!pending.empty()) {
    const Stage* current = pending.back();
    pending.pop_back();
    if (current == &target) {
      return true;
    }
    if (!visited.insert(current).second) {
      continue;
    }
    for (const Stage* input : current->inputs()) {
      pending.push_back(input);
    }
  }
  return false;
}

}  // namespace detail

template <class TokenT, class Result>
class BasicFlow {
 public:
  using Stage = BasicStage<TokenT, Result>;

  BasicFlow() = default;
  ~BasicFlow() = default;

  BasicFlow(const BasicFlow&) = delete;
  BasicFlow& operator=(const BasicFlow&) = delete;
  BasicFlow(BasicFlow&& other) noexcept
      : stages_(std::move(other.stages_)), output_(std::exchange(other.output_, nullptr)) {}
  BasicFlow& operator=(BasicFlow&& other) noexcept {
    if (this != &other) {
      stages_ = std::move(other.stages_);
      output_ = std::exchange(other.output_, nullptr);
    }
    return *this;
  }

  Task<Result> execute(const TokenT& token) {
    if (output_ == nullptr) {
      co_return Result::failed(StageError::invalid_flow);
    }
    co_return co_await output_->execute(token);
  }

  bool empty() const noexcept { return stages_.empty(); }
  std::size_t stage_count() const noexcept { return stages_.size(); }
  const std::vector<std::unique_ptr<Stage>>& stages() const noexcept { return stages_; }
  Stage* output() const noexcept { return output_; }

  FlowError validate() const noexcept {
    if (output_ == nullptr) {
      return FlowError::no_output;
    }
    if (!owns(*output_)) {
      return FlowError::unknown_stage;
    }
    return FlowError::none;
  }

  void set_metrics(const Metrics* metrics) noexcept {
    for (const auto& stage : stages_) {
      stage->set_metrics(metrics);
    }
  }

  void remove_stage(Stage& stage) {
    for (auto& candidate : stages_) {
      if (candidate.get() == &stage) {
        continue;
      }
      auto& inputs = candidate->inputs_;
      inputs.erase(std::remove(inputs.begin(), inputs.end(), &stage), inputs.end());
    }
    if (output_ == &stage) {
      output_ = nullptr;
    }
    stages_.erase(std::remove_if(stages_.begin(), stages_.end(),
                                 [&stage](const std::unique_ptr<Stage>& candidate) {
                                   return candidate.get() == &stage;
                                 }),
                  stages_.end());
  }

  FlowError set_inputs(Stage& downstream, const std::vector<Stage*>& upstreams) {
    if (!owns(downstream)) {
      return FlowError::unknown_stage;
    }

    std::unordered_set<const Stage*> seen;
    for (const Stage* upstream : upstreams) {
      if (upstream == nullptr || !owns(*upstream)) {
        return FlowError::unknown_stage;
      }
      if (upstream == &downstream || detail::depends_on(*upstream, downstream)) {
        return FlowError::cycle;
      }
      if (!seen.insert(upstream).second) {
        return FlowError::duplicate_input;
      }
    }

    downstream.inputs_ = upstreams;
    return FlowError::none;
  }

 private:
  template <class OtherToken, class OtherResult>
  friend class BasicFlowBuilder;

  void add_stage(std::unique_ptr<Stage> stage) { stages_.push_back(std::move(stage)); }

  FlowError connect(Stage& upstream, Stage& downstream) {
    if (!owns(upstream) || !owns(downstream)) {
      return FlowError::unknown_stage;
    }
    for (const Stage* input : downstream.inputs()) {
      if (input == &upstream) {
        return FlowError::duplicate_input;
      }
    }
    if (detail::depends_on(upstream, downstream)) {
      return FlowError::cycle;
    }

    downstream.add_input(upstream);
    return FlowError::none;
  }

  FlowError set_output(Stage& output) noexcept {
    if (!owns(output)) {
      return FlowError::unknown_stage;
    }
    output_ = &output;
    return FlowError::none;
  }

  bool owns(const Stage& stage) const noexcept {
    for (const auto& candidate : stages_) {
      if (candidate.get() == &stage) {
        return true;
      }
    }
    return false;
  }

  std::vector<std::unique_ptr<Stage>> stages_;
  Stage* output_ = nullptr;
};

}  // namespace mediaflow::core
