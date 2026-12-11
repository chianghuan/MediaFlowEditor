// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <utility>

#include "mediaflow/editor/clip_decode_session.hpp"
#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {

// ClipDecodeOp：按 ClipId 取专属解码会话解码一帧，并把解码期动态元数据随帧携带。
core::Task<core::NodeOutputs> eval_clip_decode(OpContext& ctx, const core::ClipDecodeOp& op,
                                               std::span<const core::EvaluatedInput>,
                                               const core::VideoToken& token) {
  auto guard = ctx.sessions().acquire_active(op.clip_id, op.source_id);
  if (!guard) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* sess = static_cast<RealClipDecodeSession*>(guard.value().get());
  core::VideoResult decoded = co_await sess->decode(op, token, ctx.runtime.metrics);
  if (decoded.status != core::ExecStatus::ok) {
    co_return core::NodeOutputs::status_only(decoded.status, decoded.error);
  }
  core::BufferHandle pkt_h = ctx.packet_pool.acquire();
  if (!pkt_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* pkt = pkt_h.as<DynamicDecodedPacket>();
  sess->fill_meta(*pkt);
  pkt->raw_frame = std::move(decoded.frame);
  co_return core::NodeOutputs::single(core::FrameRef(std::move(pkt_h)));
}

}  // namespace mediaflow::editor
