#include "mediaflow/editor/present_geometry.hpp"

namespace mediaflow::editor {

PresentRect fit_into(std::uint32_t canvas_width, std::uint32_t canvas_height,
                     std::uint32_t viewport_width, std::uint32_t viewport_height) noexcept {
  PresentRect rect;
  if (canvas_width == 0 || canvas_height == 0 || viewport_width == 0 || viewport_height == 0) {
    return rect;
  }

  // 交叉相乘比较两种约束下的目标高度，避免浮点误差（64 位乘积不会溢出）。
  const std::uint64_t width_bound =
      static_cast<std::uint64_t>(viewport_width) * canvas_height;
  const std::uint64_t height_bound =
      static_cast<std::uint64_t>(viewport_height) * canvas_width;
  if (width_bound <= height_bound) {
    rect.width = viewport_width;
    rect.height = static_cast<std::uint32_t>(
        (width_bound + canvas_width / 2) / canvas_width);
  } else {
    rect.height = viewport_height;
    rect.width = static_cast<std::uint32_t>(
        (height_bound + canvas_height / 2) / canvas_height);
  }

  // 极小视口下四舍五入可能得到 0：至少保留一个像素，避免空画面。
  if (rect.width == 0) {
    rect.width = 1;
  }
  if (rect.height == 0) {
    rect.height = 1;
  }
  if (rect.width > viewport_width) {
    rect.width = viewport_width;
  }
  if (rect.height > viewport_height) {
    rect.height = viewport_height;
  }

  rect.x = (viewport_width - rect.width) / 2;
  rect.y = (viewport_height - rect.height) / 2;
  return rect;
}

}  // namespace mediaflow::editor
