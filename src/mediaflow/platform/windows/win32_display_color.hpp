// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Windows 显示器色彩管理检测与色域映射工具（仅 platform/windows 使用）：
// - 检测目标显示器是否已开启 Win11 ACM（自动色彩管理）或 HDR（Advanced Color）；
//   若 DWM 已接管色彩管理则返回单位阵（enabled = false），避免二次压色；
// - 否则优先读取显示器绑定 ICC Profile 的 rXYZ / gXYZ / bXYZ 矩阵标签，
//   兜底读取 IDXGIOutput6 原生三原色坐标，计算线性光 sRGB → Display 3×3 色域矩阵。
//
// 本头文件不暴露 <windows.h> 或 Vulkan 头文件。

#include <array>
#include <cstddef>
#include <cstdint>

namespace mediaflow::platform::windows {

struct DisplayColorMatrix3x3 {
  bool enabled = false;
  bool advanced_color_active = false;
  std::array<float, 4> row0{1.0F, 0.0F, 0.0F, 0.0F};
  std::array<float, 4> row1{0.0F, 1.0F, 0.0F, 0.0F};
  std::array<float, 4> row2{0.0F, 0.0F, 1.0F, 0.0F};
};

// 查询窗口句柄（HWND，不透明指针）所在显示器的 sRGB → Display 线性光 3×3 矩阵。
DisplayColorMatrix3x3 query_window_display_color(void* hwnd) noexcept;

// 从原始 ICC Profile 字节流解析 rXYZ / gXYZ / bXYZ 并计算 sRGB → Display 3×3 矩阵（供单测与内部调用）。
DisplayColorMatrix3x3 compute_display_color_from_icc(const std::uint8_t* icc_data,
                                                     std::size_t icc_size) noexcept;

// 从显示器 CIE xy 原生三原色与白点计算 sRGB → Display 3×3 矩阵（供单测与 DXGI 兜底调用）。
DisplayColorMatrix3x3 compute_display_color_from_primaries(double rx, double ry, double gx,
                                                           double gy, double bx, double by,
                                                           double wx, double wy) noexcept;

}  // namespace mediaflow::platform::windows
