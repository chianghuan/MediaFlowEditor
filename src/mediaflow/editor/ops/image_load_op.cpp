// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {

// ImageLoadOp：图片素材按 SourceId 一次性解码并缓存，后续帧直接复用同一帧载荷。
core::Task<core::NodeOutputs> eval_image_load(OpContext& ctx, const core::ImageLoadOp& op,
                                              std::span<const core::EvaluatedInput>,
                                              const core::VideoToken&) {
  {
    std::lock_guard<std::mutex> lock(ctx.image_cache_mutex);
    if (const auto it = ctx.image_cache.find(op.source_id); it != ctx.image_cache.end()) {
      co_return core::NodeOutputs::single(it->second);
    }
  }

  const std::optional<std::string> path = ctx.source_path(op.source_id);
  if (!path.has_value()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  hal::ImageDecodeOptions opts;
  opts.max_width = 4096U;
  opts.max_height = 4096U;
  std::optional<hal::DecodedImage> decoded_img;
  for (auto& dec : ctx.image_decoders) {
    if (!dec) continue;
    auto res = dec->decode_file(*path, opts);
    if (res && res.value().frame.valid()) {
      decoded_img = std::move(res.value());
      break;
    }
  }
  if (!decoded_img.has_value()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }

  core::BufferHandle pkt_h = ctx.packet_pool.acquire();
  if (!pkt_h.valid()) {
    co_return core::NodeOutputs::failed(core::ExecError::execution_failed);
  }
  auto* pkt = pkt_h.as<DynamicDecodedPacket>();
  pkt->raw_frame = std::move(decoded_img->frame);
  pkt->kind = hal::TextureKind::cpu_buffer;
  pkt->layout = pixel_layout_from_hal(decoded_img->format);
  pkt->width = decoded_img->width;
  pkt->height = decoded_img->height;
  pkt->color = decoded_img->color;
  core::FrameRef cached(std::move(pkt_h));
  {
    std::lock_guard<std::mutex> lock(ctx.image_cache_mutex);
    ctx.image_cache.emplace(op.source_id, cached);
  }
  co_return core::NodeOutputs::single(std::move(cached));
}

}  // namespace mediaflow::editor
