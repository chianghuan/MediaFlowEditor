// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Apple 原生静态图片解码器（ImageIO / CGImageSource，macOS 与 iOS 共享）：
//
// - 经 BackendRegistry（BackendKind::image_decoder, name="imageio"）注册；
// - 原生支持 PNG（含透明通道）、JPEG、WebP、HEIC/HEIF、AVIF、GIF/TIFF，自动处理 EXIF 方向、
//   Display-P3 -> sRGB 色彩管理，并在解码阶段按最大边长直接硬件/子采样缩图；
// - 输出直通 Alpha 的 BGRA8，与桌面合成布局完全一致。

#include <cstddef>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/image_decoder.hpp"

namespace mediaflow::platform::apple {

class ImageIOImageDecoder final : public hal::IImageDecoder {
 public:
  ImageIOImageDecoder() = default;
  ~ImageIOImageDecoder() override = default;

  std::string_view name() const noexcept override { return "imageio"; }

  core::Expected<hal::DecodedImage> decode_file(
      std::string_view path, const hal::ImageDecodeOptions& options = {}) override;

 private:
  core::BufferHandle allocate_buffer(std::size_t bytes);

  std::mutex pool_mutex_;
  std::unordered_map<std::size_t, std::unique_ptr<core::FrameBufferPool>> pools_;
};

}  // namespace mediaflow::platform::apple
