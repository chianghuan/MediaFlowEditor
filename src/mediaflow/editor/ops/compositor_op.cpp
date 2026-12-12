// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <utility>
#include <vector>

#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {

// CompositorOp：多轨按 layer 顺序合成为最终画布，单次 GPU 多图层 source_over 完成。
core::Task<core::NodeOutputs> eval_compositor(OpContext& ctx, const core::CompositorOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (token.expired_for_playback()) {
    co_return core::NodeOutputs::skipped();
  }
  std::vector<hal::RenderLayer> render_layers;
  render_layers.reserve(inputs.size());
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (inputs[i].status != core::ExecStatus::ok || !inputs[i].frame.valid()) {
      continue;
    }
    hal::RenderLayer layer;
    layer.texture = inputs[i].frame;
    if (i < op.layers.size()) {
      layer.transform = transform_matrix(op.layers[i].transform);
      layer.opacity = static_cast<float>(op.layers[i].opacity);
    } else {
      layer.transform = transform_matrix(core::LayerTransform{});
      layer.opacity = 1.0F;
    }
    layer.blend = hal::BlendMode::source_over;
    render_layers.push_back(std::move(layer));
  }
  if (render_layers.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (!ctx.ensure_renderer_configured(op.canvas_width, op.canvas_height).ok()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(render_layers.data(), render_layers.size()),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace mediaflow::editor
