// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <memory>
#include <type_traits>
#include <utility>

#include "mediaflow/core/runtime/flow.hpp"

namespace mediaflow::core {

template <class TokenT, class Result>
struct BasicFlowBuildResult {
  BasicFlow<TokenT, Result> flow;
  FlowError error = FlowError::none;

  bool ok() const noexcept { return error == FlowError::none; }
};

template <class TokenT, class Result>
class BasicFlowBuilder {
 public:
  using Flow = BasicFlow<TokenT, Result>;
  using Stage = BasicStage<TokenT, Result>;
  using BuildResult = BasicFlowBuildResult<TokenT, Result>;

  BasicFlowBuilder() = default;
  explicit BasicFlowBuilder(Flow flow) noexcept : flow_(std::move(flow)) {}

  BasicFlowBuilder(const BasicFlowBuilder&) = delete;
  BasicFlowBuilder& operator=(const BasicFlowBuilder&) = delete;

  Flow& flow() noexcept { return flow_; }
  const Flow& flow() const noexcept { return flow_; }

  template <class StageType, class... Args>
  StageType& add_stage(Args&&... args) {
    static_assert(std::is_base_of_v<Stage, StageType>);
    auto stage = std::make_unique<StageType>(std::forward<Args>(args)...);
    StageType& result = *stage;
    flow_.add_stage(std::move(stage));
    return result;
  }

  FlowError connect(Stage& upstream, Stage& downstream) {
    return flow_.connect(upstream, downstream);
  }

  FlowError set_output(Stage& output) noexcept { return flow_.set_output(output); }

  BuildResult build() noexcept {
    const FlowError error = flow_.validate();
    return BuildResult{std::move(flow_), error};
  }

 private:
  Flow flow_;
};

}  // namespace mediaflow::core
