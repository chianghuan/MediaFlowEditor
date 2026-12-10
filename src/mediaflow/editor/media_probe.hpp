// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 素材探测工具（对外提供）。
//
// 草稿模型要求画布尺寸与时间线时长显式给出；宿主若只有「一个素材文件」，需要
// 先探测容器才能合成草稿。编辑器加载草稿本身不走这条路径：画布一律以草稿为准，
// 与素材真实分辨率无关。
//
// 本工具只打开容器读取流信息，不解码、不建图、不播放。

#include <chrono>
#include <cstdint>
#include <string_view>

#include "mediaflow/core/error.hpp"

namespace mediaflow::editor {

struct MediaProbe {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  // 容器声明的时长；容器未声明时为零，由调用方决定兜底。
  std::chrono::nanoseconds duration{0};
};

// 打开容器并返回主视频流的尺寸与时长。
// 打不开容器或没有视频流时返回错误码。
core::Expected<MediaProbe> probe_media(std::string_view path);

}  // namespace mediaflow::editor
