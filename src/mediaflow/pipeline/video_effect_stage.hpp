// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// VideoEffectStage：基础视频效果（3D LUT + 透明度）（D-C / D14 第 3 条）。
//
// 纯函数实现：输出只由输入帧与当前参数决定，不缓存跨帧状态，因此
// 同一参数轨迹在播放与导出下产生相同帧；参数回退后也回到相同输出。
//
// 契约：
// 1. 只接受 rgba8 紧凑帧；LUT 为 size^3 三次查表（r 变化最快），最近邻采样。
// 2. 透明度只作用于 alpha；opacity 超出 [0,1] 或 LUT 尺寸不一致时显式失败。
// 3. set_params() 在阶段执行器亲和上下文中调用（装配期或参数变更点）。

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::pipeline {

struct Lut3D {
  std::uint32_t size = 0;
  // 长度必须为 size^3 * 3；索引顺序：r 最快，其次 g，最后 b。
  std::vector<std::uint8_t> rgb;

  bool valid() const noexcept;
};

struct VideoEffectParams {
  double opacity = 1.0;
  // 不可变发布：替换指针即参数变更，不需要在阶段内做失效管理。
  std::shared_ptr<const Lut3D> lut;
};

struct VideoEffectConfig {
  VideoFrameFormat frame;  // layout 必须为 rgba8
};

class VideoEffectStage final : public core::VideoStage {
 public:
  VideoEffectStage(std::string_view name, core::Executor& executor, VideoEffectConfig config);
  ~VideoEffectStage() override = default;

  VideoEffectStage(const VideoEffectStage&) = delete;
  VideoEffectStage& operator=(const VideoEffectStage&) = delete;

  void set_params(VideoEffectParams params);
  const VideoEffectParams& params() const noexcept { return params_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  VideoEffectConfig config_;
  VideoEffectParams params_;
  core::FrameBufferPool output_pool_;
};

}  // namespace mediaflow::pipeline
