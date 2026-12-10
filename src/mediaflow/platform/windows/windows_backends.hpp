// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 平台后端注册入口：
// 将 Windows 原生能力（如 WIC 静态图片解码器）注册到 core::BackendRegistry，上层经能力工厂选用。

#include <string_view>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"

namespace mediaflow::platform::windows {

inline constexpr std::string_view kWicImageDecoderName = "wic";
inline constexpr std::string_view kWicImageEncoderName = "wic";

// 向 registry 注册 Windows 平台能力（包含 "wic" 静态图片解码与编码后端）。
core::Status register_windows_backends(core::BackendRegistry& registry);

}  // namespace mediaflow::platform::windows
