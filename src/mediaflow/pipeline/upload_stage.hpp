// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// UploadStage：把解码产物导入 GPU 纹理（design D17 / UploadStage 与纹理缓存）。
//
// 契约：
// 1. 只做导入，不复制整帧：ExternalTexture 直接引用解码载荷指针，走渲染抽象的
//    零拷贝路径；平台不支持时由后端返回错误码，本阶段显式失败而非静默拷贝。
// 2. 输出载荷是 GpuTexture（native texture + fence + 宽高/格式），池键由
//    (kind, size, format) 决定，纹理池由 IGpuContext 缓存并复用。
// 3. 色彩描述逐跳携带，不从码流猜测。

#include <string_view>

#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::pipeline {

struct UploadConfig {
  // 目标纹理形态；同时用于导入描述的宽高与格式。
  hal::TextureDescriptor texture;
  hal::ColorInfo color;
  // 解码载荷的形态：硬解为 platform_buffer，软解为 cpu_buffer（由后端上传）。
  hal::TextureKind input_kind = hal::TextureKind::platform_buffer;
};

class UploadStage final : public core::VideoStage {
 public:
  UploadStage(std::string_view name, core::Executor& executor, hal::IGpuContext& context,
              UploadConfig config);
  ~UploadStage() override = default;

  UploadStage(const UploadStage&) = delete;
  UploadStage& operator=(const UploadStage&) = delete;

  const UploadConfig& config() const noexcept { return config_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  hal::IGpuContext& context_;
  UploadConfig config_;
};

}  // namespace mediaflow::pipeline
