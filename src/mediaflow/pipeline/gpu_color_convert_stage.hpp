// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// GpuColorConvertStage：单轨 GPU 色彩转换与展示朝向归一化阶段。
//
// 职责：
// 1. 承接 UploadStage 产出的原生 GPU 纹理（NV12 / YUV420P / BGRA8 / RGBA8）；
// 2. 在 GPU 上单 Pass 完成硬件双线性色度上采样、Range/Matrix、线性光 Primaries 3×3
//    以及可选 SAR/水平翻转/顺时针旋转归一化；
// 3. 输出统一工作空间纹理（如 BGRA8 native_texture），供后续单轨 Effect 子图或
//    CompositorStage 消费；
// 4. 纯跨平台实现，不依赖任何平台 SDK，底层委托 hal::IGpuColorProcessor。

#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::pipeline {

struct GpuColorConvertConfig {
  std::uint32_t output_width = 0;
  std::uint32_t output_height = 0;
  hal::PixelFormat output_format = hal::PixelFormat::bgra8;
  hal::ColorInfo output_color;
  int rotation_cw = 0;
  bool flip_horizontal = false;
};

class GpuColorConvertStage final : public core::VideoStage {
 public:
  GpuColorConvertStage(std::string_view name, core::Executor& executor,
                       hal::IGpuColorProcessor& processor, GpuColorConvertConfig config);
  ~GpuColorConvertStage() override = default;

  GpuColorConvertStage(const GpuColorConvertStage&) = delete;
  GpuColorConvertStage& operator=(const GpuColorConvertStage&) = delete;

  const GpuColorConvertConfig& config() const noexcept { return config_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  hal::IGpuColorProcessor& processor_;
  GpuColorConvertConfig config_;
};

}  // namespace mediaflow::pipeline
