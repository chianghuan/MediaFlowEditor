// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {
namespace {

// 单输入直通：特效与遮罩的具体 Shader 尚未接入，保持帧原样传递以维持图结构完整。
core::Task<core::NodeOutputs> pass_through(std::span<const core::EvaluatedInput> inputs) {
  if (!inputs.empty() && inputs[0].status == core::ExecStatus::ok) {
    co_return core::NodeOutputs::single(inputs[0].frame);
  }
  co_return core::NodeOutputs::missing();
}

}  // namespace

core::Task<core::NodeOutputs> eval_effect(OpContext&, const core::EffectOp&,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken&) {
  return pass_through(inputs);
}

core::Task<core::NodeOutputs> eval_mask_apply(OpContext&, const core::MaskApplyOp&,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken&) {
  return pass_through(inputs);
}

}  // namespace mediaflow::editor
