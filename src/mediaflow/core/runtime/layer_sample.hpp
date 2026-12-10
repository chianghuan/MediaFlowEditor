// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 图层样本：轨道链对单个 token 的输出单元（design D4）。
//
// 一条轨道在一个 token 下最多产出两个样本：普通时刻一个；转场重叠区间为
// A/B 两个（按 alpha 混合）。图层属于 clip，因此同一轨道的不同样本可以
// 携带不同 layer。样本只描述「已解出的一层画面」，不参与渲染顺序决策。

#include <cstddef>
#include <cstdint>

#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/request.hpp"  // TrackId / ClipId

namespace mediaflow::core {

inline constexpr std::size_t kMaxLayerSamples = 2;

// 图层几何变换（像素制）：scale 为目标像素 / 源像素，translate 为目标像素；
// 先缩放后平移，默认恒等。渲染器按 source = (dest + 0.5 - translate) / scale 取样。
struct LayerTransform {
  double scale_x = 1.0;
  double scale_y = 1.0;
  double translate_x = 0.0;
  double translate_y = 0.0;
};

struct LayerSample {
  FrameRef frame;
  TrackId track = 0;
  ClipId clip = 0;
  std::uint32_t layer = 0;
  double alpha = 1.0;
  LayerTransform transform{};

  bool valid() const noexcept { return frame.valid(); }
};

}  // namespace mediaflow::core
