// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/present_geometry.hpp"

namespace mediaflow::editor {

PresentMapping compute_present_mapping(std::uint32_t canvas_width, std::uint32_t canvas_height,
                                       std::uint32_t target_width, std::uint32_t target_height,
                                       FillMode mode) noexcept {
  PresentMapping mapping;
  if (canvas_width == 0 || canvas_height == 0 || target_width == 0 || target_height == 0) {
    return mapping;
  }

  if (mode == FillMode::stretch) {
    mapping.src = PresentRect{0, 0, canvas_width, canvas_height};
    mapping.dst = PresentRect{0, 0, target_width, target_height};
    return mapping;
  }

  // 交叉相乘比较宽高比，避免浮点误差（64 位乘积不会溢出）。
  const std::uint64_t width_bound =
      static_cast<std::uint64_t>(target_width) * canvas_height;
  const std::uint64_t height_bound =
      static_cast<std::uint64_t>(target_height) * canvas_width;

  if (mode == FillMode::aspect_fill) {
    mapping.dst = PresentRect{0, 0, target_width, target_height};
    if (width_bound <= height_bound) {
      // 目标更窄/更高：保留画布完整高度，居中裁切画布左右两侧。
      mapping.src.height = canvas_height;
      mapping.src.width = static_cast<std::uint32_t>(
          (width_bound + target_height / 2) / target_height);
    } else {
      // 目标更宽/更矮：保留画布完整宽度，居中裁切画布上下两侧。
      mapping.src.width = canvas_width;
      mapping.src.height = static_cast<std::uint32_t>(
          (height_bound + target_width / 2) / target_width);
    }
    if (mapping.src.width == 0) {
      mapping.src.width = 1;
    }
    if (mapping.src.height == 0) {
      mapping.src.height = 1;
    }
    if (mapping.src.width > canvas_width) {
      mapping.src.width = canvas_width;
    }
    if (mapping.src.height > canvas_height) {
      mapping.src.height = canvas_height;
    }
    mapping.src.x = (canvas_width - mapping.src.width) / 2;
    mapping.src.y = (canvas_height - mapping.src.height) / 2;
    return mapping;
  }

  // FillMode::aspect_fit（默认）：完整容纳源画布，目标居中留黑边。
  mapping.src = PresentRect{0, 0, canvas_width, canvas_height};
  if (width_bound <= height_bound) {
    mapping.dst.width = target_width;
    mapping.dst.height = static_cast<std::uint32_t>(
        (width_bound + canvas_width / 2) / canvas_width);
  } else {
    mapping.dst.height = target_height;
    mapping.dst.width = static_cast<std::uint32_t>(
        (height_bound + canvas_height / 2) / canvas_height);
  }

  if (mapping.dst.width == 0) {
    mapping.dst.width = 1;
  }
  if (mapping.dst.height == 0) {
    mapping.dst.height = 1;
  }
  if (mapping.dst.width > target_width) {
    mapping.dst.width = target_width;
  }
  if (mapping.dst.height > target_height) {
    mapping.dst.height = target_height;
  }
  mapping.dst.x = (target_width - mapping.dst.width) / 2;
  mapping.dst.y = (target_height - mapping.dst.height) / 2;
  return mapping;
}

PresentRect fit_into(std::uint32_t canvas_width, std::uint32_t canvas_height,
                     std::uint32_t viewport_width, std::uint32_t viewport_height) noexcept {
  return compute_present_mapping(canvas_width, canvas_height, viewport_width, viewport_height,
                                 FillMode::aspect_fit)
      .dst;
}

}  // namespace mediaflow::editor
