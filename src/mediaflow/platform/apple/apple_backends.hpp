// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Apple 平台共享后端注册入口（macOS / iOS 共用）：
// 将 VideoToolbox 硬件视频解码器注册到 core::BackendRegistry，上层经能力工厂选用。

#include <string_view>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"

namespace mediaflow::platform::apple {

inline constexpr std::string_view kVideoToolboxDecoderName = "videotoolbox";
inline constexpr std::string_view kImageIOImageDecoderName = "imageio";
inline constexpr std::string_view kImageIOImageEncoderName = "imageio";

// 向 registry 注册 Apple 平台能力（包含 "videotoolbox" 视频硬解与 "imageio" 静态图片编解码）。
core::Status register_apple_backends(core::BackendRegistry& registry);

}  // namespace mediaflow::platform::apple
