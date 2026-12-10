// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 静态图片解码器 HAL 契约：
//
// - 平台无关抽象：上层（pipeline / editor）只依赖本接口，不直接引用 FFmpeg、ImageIO、
//   WIC 或 Android ImageDecoder；
// - 通过 BackendRegistry（BackendKind::image_decoder）按平台注册原生后端（如 Apple ImageIO、
//   Windows WIC、Android AImageDecoder），未注册或不支持时回落内建 FFmpeg 软解；
// - 统一输出 BGRA8（直通 Alpha，与桌面合成/上传布局一致）并自动应用 EXIF/DisplayMatrix
//   方向与可选最大边长等比降采样，避免 4K/12MP 照片撑爆内存。

#include <cstdint>
#include <string_view>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/hal/media_info.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::hal {

struct ImageDecodeOptions {
  // 可选尺寸上限（像素）：为 0 表示不限制；非 0 时按原图宽高比等比缩小到不超过上限，
  // 不会放大低于上限的小图。
  std::uint32_t max_width = 0;
  std::uint32_t max_height = 0;
};

struct DecodedImage {
  core::FrameRef frame;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  PixelFormat format = PixelFormat::bgra8;
  ColorInfo color{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::identity,
                  ColorRange::full, BitDepth::bit8};
};

class IImageDecoder : public core::Backend {
 public:
  ~IImageDecoder() override = default;

  core::BackendKind kind() const noexcept override { return core::BackendKind::image_decoder; }

  // 解码本地图片文件为单帧 BGRA8（支持 PNG 透明通道 / JPEG / WebP / BMP 等）。
  virtual core::Expected<DecodedImage> decode_file(std::string_view path,
                                                   const ImageDecodeOptions& options = {}) = 0;
};

}  // namespace mediaflow::hal
