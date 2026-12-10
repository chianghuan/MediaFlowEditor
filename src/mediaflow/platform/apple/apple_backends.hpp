#pragma once

// Apple 平台共享后端注册入口（macOS / iOS 共用）：
// 将 VideoToolbox 硬件视频解码器注册到 core::BackendRegistry，上层经能力工厂选用。

#include <string_view>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"

namespace mediaflow::platform::apple {

inline constexpr std::string_view kVideoToolboxDecoderName = "videotoolbox";

// 向 registry 注册 Apple 平台能力（当前包含 "videotoolbox" 视频硬解后端）。
core::Status register_apple_backends(core::BackendRegistry& registry);

}  // namespace mediaflow::platform::apple
