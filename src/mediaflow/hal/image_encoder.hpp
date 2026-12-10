// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 静态图片编码器 HAL 契约：
//
// - 平台无关抽象：上层（MediaFlowGrabber / CLI）只依赖本接口，不直接引用 FFmpeg / WIC / ImageIO；
// - 支持输出 PNG（含 Alpha）、JPEG、BMP（32-bit BGRA）与原始平面 YUV420P；
// - 落盘支持同目录 .part 临时文件原子替换，避免产生残缺图片。

#include <cstdint>
#include <string_view>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/media_info.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::hal {

enum class ImageEncodeFormat : std::uint8_t {
  png = 0,
  jpeg,
  bmp,
  yuv420p,
};

struct ImageEncodeOptions {
  ImageEncodeFormat format = ImageEncodeFormat::png;
  // JPEG 编码画质 [1, 100]，其它格式忽略。
  int jpeg_quality = 90;
  // YUV420P 转换使用的色彩标准（默认 BT.709 / Limited）。
  ColorInfo color{ColorPrimaries::bt709, TransferFunction::sdr, MatrixCoefficients::bt709,
                  ColorRange::limited, BitDepth::bit8};
};

struct ImageInput {
  const std::uint8_t* data = nullptr;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t stride = 0;
  PixelFormat format = PixelFormat::bgra8;
};

class IImageEncoder : public core::Backend {
 public:
  ~IImageEncoder() override = default;

  core::BackendKind kind() const noexcept override { return core::BackendKind::image_encoder; }

  virtual core::Expected<std::vector<std::uint8_t>> encode_to_memory(
      const ImageInput& image, const ImageEncodeOptions& options = {}) = 0;

  virtual core::Status encode_to_file(const ImageInput& image, std::string_view path,
                                      const ImageEncodeOptions& options = {}) = 0;
};

}  // namespace mediaflow::hal
