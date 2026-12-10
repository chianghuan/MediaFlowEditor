// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 静态图片源阶段：把静态图片素材解码并导入纹理后按 SourceId 缓存，每拍 O(1) 复用。
//
// - 跳过 DemuxStage / VideoDecodeStage / FrameReorderBuffer / ColorConvertStage / UploadStage；
// - 按构造注入的解码器优先级顺序尝试（平台原生后端优先，FFmpeg 软解兜底）；
// - 支持同轨多张不同静态图片顺序衔接（按 ClipRequest::source 懒解码并缓存）。

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/image_decoder.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::pipeline {

class ImageSourceStage final : public core::VideoStage {
 public:
  ImageSourceStage(std::string_view name, core::Executor& executor, hal::IGpuContext& context,
                   std::vector<std::unique_ptr<hal::IImageDecoder>> decoders,
                   std::unordered_map<core::SourceId, std::string> source_paths,
                   hal::ImageDecodeOptions decode_options = {});
  ~ImageSourceStage() override = default;

  ImageSourceStage(const ImageSourceStage&) = delete;
  ImageSourceStage& operator=(const ImageSourceStage&) = delete;

  std::size_t cached_count() const noexcept { return cache_.size(); }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  struct CachedEntry {
    core::FrameRef texture;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
  };

  hal::IGpuContext& context_;
  // 声明顺序保证 cache_ 先于 decoders_ 析构，使缓冲句柄在所属帧池存活期间安全归还。
  std::vector<std::unique_ptr<hal::IImageDecoder>> decoders_;
  std::unordered_map<core::SourceId, std::string> source_paths_;
  hal::ImageDecodeOptions decode_options_;
  std::unordered_map<core::SourceId, CachedEntry> cache_;
};

}  // namespace mediaflow::pipeline
