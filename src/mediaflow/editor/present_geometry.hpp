#pragma once

// 画布 -> 视口的呈现几何：等比缩放并居中留边（design D2）。
//
// 合成按画布出图，视口只影响呈现；这里的纯计算供各平台输出面共用。

#include <cstdint>

namespace mediaflow::editor {

// 画布内容在视口中的落点；未覆盖的区域由输出面填黑边。
struct PresentRect {
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 等比缩放：短边受约束，结果居中。任一维度为 0 时返回空矩形。
PresentRect fit_into(std::uint32_t canvas_width, std::uint32_t canvas_height,
                     std::uint32_t viewport_width, std::uint32_t viewport_height) noexcept;

}  // namespace mediaflow::editor
