// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <algorithm>
#include <array>
#include <utility>

#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {
namespace {

// 交叠转场的双层叠化：A 满不透明铺底，B 按 progress 淡入，全程停留在 GPU 零回读路径。
core::Task<core::NodeOutputs> dissolve(OpContext& ctx, std::span<const core::EvaluatedInput> inputs,
                                       float progress, const core::VideoToken& token) {
  const auto* tex_a = inputs[0].frame.as<hal::GpuTexture>();
  if (tex_a == nullptr || tex_a->width == 0 || tex_a->height == 0) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  if (!ctx.ensure_renderer_configured(tex_a->width, tex_a->height).ok()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  std::array<hal::RenderLayer, 2> layers{};
  layers[0].texture = inputs[0].frame;
  layers[0].transform = transform_matrix(core::LayerTransform{});
  layers[0].opacity = 1.0F;
  layers[0].blend = hal::BlendMode::source_over;
  layers[1].texture = inputs[1].frame;
  layers[1].transform = transform_matrix(core::LayerTransform{});
  layers[1].opacity = std::clamp(progress, 0.0F, 1.0F);
  layers[1].blend = hal::BlendMode::source_over;

  const hal::RenderRequest req{
      .layers = std::span<const hal::RenderLayer>(layers.data(), layers.size()),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
  };
  auto rendered = co_await ctx.renderer.compositor_renderer()->render(req, token);
  if (!rendered || !rendered.value().frame.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  co_return core::NodeOutputs::single(std::move(rendered.value().frame));
}

}  // namespace

// TransitionOp：2/3/4 输入交叠转场，按 progress 在两端之间叠化。
core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token) {
  if (inputs.empty()) {
    co_return core::NodeOutputs::missing();
  }
  if (inputs.size() == 1 || op.progress <= 0.0F) {
    co_return inputs[0].status == core::ExecStatus::ok
        ? core::NodeOutputs::single(inputs[0].frame)
        : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
  }
  if (op.progress >= 1.0F) {
    co_return inputs[1].status == core::ExecStatus::ok
        ? core::NodeOutputs::single(inputs[1].frame)
        : core::NodeOutputs::status_only(inputs[1].status, inputs[1].error);
  }
  if (inputs[0].status != core::ExecStatus::ok || inputs[1].status != core::ExecStatus::ok ||
      !inputs[0].frame.valid() || !inputs[1].frame.valid()) {
    co_return core::NodeOutputs::missing();
  }
  co_return co_await dissolve(ctx, inputs, op.progress, token);
}

}  // namespace mediaflow::editor
