// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/compositor_stage.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace mediaflow::pipeline {

namespace {

using core::StageError;
using core::VideoResult;

// 列主序 4x4：先缩放后平移。
std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept {
  return {static_cast<float>(transform.scale_x), 0.0F, 0.0F, 0.0F,
          0.0F, static_cast<float>(transform.scale_y), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(transform.translate_x),
          static_cast<float>(transform.translate_y), 0.0F, 1.0F};
}

}  // namespace

CompositorStage::CompositorStage(std::string_view name, core::Executor& executor,
                                 std::vector<core::TrackId> tracks, hal::IRenderer& renderer,
                                 CompositorConfig config, core::TrackFallbackConfig fallback,
                                 const core::EffectParamsVersion* params)
    : EffectStage(name, executor, std::move(tracks), fallback, params),
      renderer_(renderer),
      config_(config) {}

core::Task<VideoResult> CompositorStage::on_render(
    const core::VideoToken& token, const std::vector<core::TrackResult>& /*tracks*/,
    const core::OrderedLayers& layers, const core::EffectParams* params) {
  if (layers.empty()) {
    // 本拍没有任何图层：不渲染、不呈现。预览侧保留上一帧；导出由汇点填透明帧。
    // 轨道结束与否不再影响渲染决定（整条流的结束由播控按时间线尾判断）。
    co_return VideoResult::missing();
  }
  if (token.expired_for_playback()) {
    co_return VideoResult::skipped();
  }

  if (!configured_) {
    if (!renderer_.configure(config_.renderer).ok()) {
      co_return VideoResult::failed(StageError::execution_failed);
    }
    configured_ = true;
  }

  std::vector<hal::RenderLayer> render_layers;
  render_layers.reserve(layers.size());
  for (const core::LayerSample* sample : layers) {
    hal::RenderLayer layer;
    layer.texture = sample->frame;
    // 本拍参数优先；未覆盖的键回落到样本自带变换（尚未迁移的装配仍走这里）。
    const core::LayerTransform* transform =
        params != nullptr ? params->find(sample->track, sample->clip) : nullptr;
    layer.transform = transform_matrix(transform != nullptr ? *transform : sample->transform);
    layer.opacity = static_cast<float>(sample->alpha);
    layer.blend = config_.blend;
    render_layers.push_back(std::move(layer));
  }

  const hal::RenderRequest request{
      .layers = std::span<const hal::RenderLayer>(render_layers.data(), render_layers.size()),
      .pts = token.timeline_ts,
      .epoch = token.context.epoch,
  };
  core::Expected<hal::RenderResult> rendered = co_await renderer_.render(request, token);
  if (!rendered) {
    co_return VideoResult::failed(StageError::execution_failed);
  }
  if (!rendered.value().frame.valid()) {
    co_return VideoResult::failed(StageError::execution_failed);
  }

  ++renders_;
  co_return VideoResult::success(std::move(rendered.value().frame));
}

std::optional<core::LayerSample> CompositorStage::on_placeholder(
    const core::VideoToken& /*token*/, const core::TrackResult& track) {
  core::BufferHandle handle = renderer_.context().texture_pool(config_.renderer.output).acquire();
  if (!handle.valid()) {
    return std::nullopt;
  }
  if (auto* texture = handle.as<hal::GpuTexture>(); texture != nullptr) {
    texture->color = config_.renderer.output_color;
  }

  core::LayerSample sample;
  sample.frame = core::FrameRef(std::move(handle));
  sample.track = track.track;
  sample.clip = 0;
  sample.layer = config_.placeholder_layer;
  sample.alpha = config_.placeholder_alpha;
  return sample;
}

}  // namespace mediaflow::pipeline
