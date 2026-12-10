// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// TransitionStage：同一轨道前后片段 A/B 的转场混合（D-B）。
//
// 参数通道：转场参数在装配期由构造函数注入（阶段参数通道），不进入 token。
// 每 token 的进度由 `token.timeline_ts` 纯函数推导，可重放且不缓存。
//
// 契约：
// 1. 输入 0 = A（前一段），输入 1 = B（后一段）。
// 2. start 之前输出 A，end 之后输出 B，区间内逐像素线性混合（含 alpha）。
// 3. 任一路缺失返回 missing（转场需要两段素材）；失败原样上抛。

#include <chrono>
#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::pipeline {

enum class TransitionMode : std::uint8_t {
  cross_dissolve = 0,
};

struct TransitionConfig {
  VideoFrameFormat frame;  // layout 必须为 rgba8；A/B 必须同宽高
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds duration{0};
  TransitionMode mode = TransitionMode::cross_dissolve;

  // 区间进度：start 前为 0，end 后为 1，区间内线性。
  double progress(std::chrono::nanoseconds timestamp) const noexcept;
};

class TransitionStage final : public core::VideoStage {
 public:
  TransitionStage(std::string_view name, core::Executor& executor, TransitionConfig config);
  ~TransitionStage() override = default;

  TransitionStage(const TransitionStage&) = delete;
  TransitionStage& operator=(const TransitionStage&) = delete;

  const TransitionConfig& config() const noexcept { return config_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  TransitionConfig config_;
  core::FrameBufferPool output_pool_;
};

}  // namespace mediaflow::pipeline
