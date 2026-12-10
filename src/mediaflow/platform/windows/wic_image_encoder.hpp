// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 原生静态图片编码器（WIC: Windows Imaging Component）：
//
// - 经 BackendRegistry（BackendKind::image_encoder, name="wic"）注册；
// - 原生支持 PNG（保留 Alpha）、JPEG（支持质量参数）与 BMP；
// - 遇原始 YUV420P 返回 unsupported_format，由上层无缝回落 FFmpegSoftImageEncoder。

#include <string_view>
#include <vector>

#include "mediaflow/hal/image_encoder.hpp"

namespace mediaflow::platform::windows {

class WicImageEncoder final : public hal::IImageEncoder {
 public:
  WicImageEncoder() = default;
  ~WicImageEncoder() override = default;

  std::string_view name() const noexcept override { return "wic"; }

  core::Expected<std::vector<std::uint8_t>> encode_to_memory(
      const hal::ImageInput& image, const hal::ImageEncodeOptions& options = {}) override;

  core::Status encode_to_file(const hal::ImageInput& image, std::string_view path,
                              const hal::ImageEncodeOptions& options = {}) override;
};

}  // namespace mediaflow::platform::windows
