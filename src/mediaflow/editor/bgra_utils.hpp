// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// editor 内部共用的 BGRA 重采样与图片编码器回落助手，消除 exporter / grabber / media_extract 间重复代码。

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "mediaflow/hal/image_encoder.hpp"

namespace mediaflow::editor::detail {

// 统一 BGRA8 双线性重采样（支持 FillMode::aspect_fit / aspect_fill / stretch，留边填不透明黑）。
void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         FillMode fill_mode) noexcept;

std::string image_format_extension(hal::ImageEncodeFormat fmt);

// 按优先级构造图片编码器链：指定后端 -> BackendRegistry 平台原生（WIC/ImageIO）-> FFmpeg 软编兜底。
std::vector<std::unique_ptr<hal::IImageEncoder>> create_image_encoders(
    const core::BackendRegistry* registry, std::string_view preferred = {});

// 依次尝试编码器链，遇平台后端不支持的格式（如 raw YUV420P）自动回落至 FFmpeg 软编。
core::Status encode_image_to_file(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const hal::ImageInput& input, std::string_view output_path,
    const hal::ImageEncodeOptions& options);

}  // namespace mediaflow::editor::detail
