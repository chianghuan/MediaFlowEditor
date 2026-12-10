// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 软图片解码器（hal::IImageDecoder 的跨平台默认兜底实现）：
//
// - 复用已链接的 libavformat + libavcodec（不引入 libswscale），支持 PNG（含透明通道）、
//   JPEG、WebP、BMP、TIFF、GIF 首帧等主流静态图；
// - 平台原生后端（Apple ImageIO / Windows WIC / Android AImageDecoder）经 BackendRegistry
//   优先提供服务，未注册或不支持时由本实现兜底；
// - 统一输出 BGRA8，自动处理 DisplayMatrix 旋转与可选最大尺寸等比降采样。

#include <cstddef>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/image_decoder.hpp"

namespace mediaflow::ffmpeg {

class FFmpegSoftImageDecoder final : public hal::IImageDecoder {
 public:
  FFmpegSoftImageDecoder() = default;
  ~FFmpegSoftImageDecoder() override = default;

  std::string_view name() const noexcept override { return "ffmpeg_soft_image"; }

  core::Expected<hal::DecodedImage> decode_file(
      std::string_view path, const hal::ImageDecodeOptions& options = {}) override;

 private:
  core::BufferHandle allocate_buffer(std::size_t bytes);

  std::mutex pool_mutex_;
  std::unordered_map<std::size_t, std::unique_ptr<core::FrameBufferPool>> pools_;
};

}  // namespace mediaflow::ffmpeg
