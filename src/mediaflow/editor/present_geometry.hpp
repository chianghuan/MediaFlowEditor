// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 画布 -> 目标（预览视口或导出编码尺寸）的呈现与重采样几何。
//
// 合成/特效始终按草稿画布出图，末端（VideoSurface 预览上屏与导出编码前 Resample）
// 共用本头的 FillMode 与 PresentMapping 计算。

#include <cstdint>

namespace mediaflow::editor {

// 预览 VideoSurface 与导出编码前 Resample 共用的画幅填充模式。
enum class FillMode : std::uint8_t {
  aspect_fit = 0,  // 等比缩放完整容纳，未覆盖区居中填黑边（默认，不裁切不变形）
  aspect_fill,     // 等比缩放铺满目标，超出部分居中裁切（无黑边不变形）
  stretch,         // 非等比拉伸铺满目标宽高
};

// 矩形区域（像素坐标）。
struct PresentRect {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 源画布采样区 -> 目标输出落点的统一双矩形映射。
struct PresentMapping {
  PresentRect src;
  PresentRect dst;
};

// 按指定 FillMode 计算源画布到目标尺寸的映射。任一维度为 0 时返回空矩形。
PresentMapping compute_present_mapping(std::uint32_t canvas_width, std::uint32_t canvas_height,
                                       std::uint32_t target_width, std::uint32_t target_height,
                                       FillMode mode = FillMode::aspect_fit) noexcept;

// 等比缩放（aspect_fit 便捷入口）：短边受约束，结果居中。任一维度为 0 时返回空矩形。
PresentRect fit_into(std::uint32_t canvas_width, std::uint32_t canvas_height,
                     std::uint32_t viewport_width, std::uint32_t viewport_height) noexcept;

}  // namespace mediaflow::editor
