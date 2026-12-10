// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// TransformStage：裁剪、最近邻缩放、翻转与顺时针旋转（D-A）。
//
// 处理顺序固定为：裁剪 → 缩放 → 翻转 → 旋转。顺序固定使结果与参数轨迹可重放，
// 也避免「缩放后翻转」与「翻转后缩放」在非整数缩放下产生不同采样。
//
// 契约：只接受 rgba8 紧凑帧；非法参数（缩放 <= 0、旋转非 90 的倍数、裁剪越界）
// 显式失败，不静默夹取。

#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::pipeline {

struct TransformConfig {
  VideoFrameFormat frame;  // layout 必须为 rgba8
  double scale_x = 1.0;
  double scale_y = 1.0;
  std::uint32_t crop_x = 0;
  std::uint32_t crop_y = 0;
  std::uint32_t crop_width = 0;   // 0 表示到右边界
  std::uint32_t crop_height = 0;  // 0 表示到下边界
  int rotation_degrees = 0;       // 0 / 90 / 180 / 270，顺时针
  bool flip_horizontal = false;
  bool flip_vertical = false;

  // 输出尺寸；配置非法时返回 0。
  std::uint32_t output_width() const noexcept;
  std::uint32_t output_height() const noexcept;
};

class TransformStage final : public core::VideoStage {
 public:
  TransformStage(std::string_view name, core::Executor& executor, TransformConfig config);
  ~TransformStage() override = default;

  TransformStage(const TransformStage&) = delete;
  TransformStage& operator=(const TransformStage&) = delete;

  const TransformConfig& config() const noexcept { return config_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  TransformConfig config_;
  core::FrameBufferPool output_pool_;
};

}  // namespace mediaflow::pipeline
