// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// ColorConvertStage：YUV→RGBA8/BGRA8，含量化范围、矩阵系数与传递函数（D-A）。
//
// 契约：
// 1. 输入为紧凑平面 YUV（420p / 422p / 444p / nv12）或 rgba8 / bgra8；输出为 rgba8 或 bgra8、
//    与输入同宽高（几何缩放归 TransformStage）。
// 2. 色度上采样为最近邻：同一色度采样点服务其覆盖的像素，结果与调度无关。
// 3. 只处理 8bit；HDR 传递函数（pq/hlg）不在本 change 内，显式失败而非静默近似。
// 4. 不读 token.context.output_kind；转换只由配置决定（D14）。

#include <string_view>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::pipeline {

struct ColorConvertConfig {
  VideoFrameFormat input;
  VideoFrameFormat output;  // layout 必须为 rgba8，宽高与 input 一致
};

class ColorConvertStage final : public core::VideoStage {
 public:
  ColorConvertStage(std::string_view name, core::Executor& executor, ColorConvertConfig config);
  ~ColorConvertStage() override = default;

  ColorConvertStage(const ColorConvertStage&) = delete;
  ColorConvertStage& operator=(const ColorConvertStage&) = delete;

  const ColorConvertConfig& config() const noexcept { return config_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  ColorConvertConfig config_;
  core::FrameBufferPool output_pool_;
};

}  // namespace mediaflow::pipeline
