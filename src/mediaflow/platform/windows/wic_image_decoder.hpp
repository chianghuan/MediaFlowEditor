// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 原生静态图片解码器（WIC: Windows Imaging Component）：
//
// - 经 BackendRegistry（BackendKind::image_decoder, name="wic"）注册，由 ImageSourceStage
//   优先选用；遇系统未安装解码器的格式（如未装扩展的 WebP/HEIC）返回 unsupported_format，
//   由上层无缝回落至 FFmpegSoftImageDecoder；
// - 原生支持 PNG（直通 Alpha）、JPEG（含 EXIF 方向）、BMP、TIFF、GIF 首帧，并在解码链内
//   直接完成等比降采样与 GUID_WICPixelFormat32bppBGRA 输出。

#include <cstddef>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/image_decoder.hpp"

namespace mediaflow::platform::windows {

class WicImageDecoder final : public hal::IImageDecoder {
 public:
  WicImageDecoder() = default;
  ~WicImageDecoder() override = default;

  std::string_view name() const noexcept override { return "wic"; }

  core::Expected<hal::DecodedImage> decode_file(
      std::string_view path, const hal::ImageDecodeOptions& options = {}) override;

 private:
  core::BufferHandle allocate_buffer(std::size_t bytes);

  std::mutex pool_mutex_;
  std::unordered_map<std::size_t, std::unique_ptr<core::FrameBufferPool>> pools_;
};

}  // namespace mediaflow::platform::windows
