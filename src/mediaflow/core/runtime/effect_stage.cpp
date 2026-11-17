#include "mediaflow/core/runtime/effect_stage.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace mediaflow::core {

namespace {

// 渲染全序：图层优先，其次轨道，最后片段。连接顺序不参与比较，只在三项
// 完全相等时由 stable_sort 保留汇合顺序作为确定性 tie-break。
bool layer_before(const LayerSample& lhs, const LayerSample& rhs) {
  if (lhs.layer != rhs.layer) {
    return lhs.layer < rhs.layer;
  }
  if (lhs.track != rhs.track) {
    return lhs.track < rhs.track;
  }
  return lhs.clip < rhs.clip;
}

}  // namespace

EffectStage::EffectStage(std::string_view name, Executor& executor, std::vector<TrackId> tracks,
                         TrackFallbackConfig fallback)
    : Stage(name, executor), tracks_(std::move(tracks)), fallback_(fallback) {}

std::optional<LayerSample> EffectStage::on_placeholder(const Token&, const TrackResult&) {
  return std::nullopt;
}

Task<StageResult> EffectStage::on_execute(const Token& token) {
  if (inputs().size() != tracks_.size()) {
    co_return StageResult::failed(StageError::invalid_flow);
  }

  const std::vector<TrackResult> tracks = co_await join_tracks(*this, tracks_, token);
  // 等齐轨道期间可能被 seek 作废：直接放弃排序与合成，避免为过期帧消耗算力。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  std::size_t sample_count = 0;
  for (const TrackResult& track : tracks) {
    if (track.ok()) {
      sample_count += track.samples().size();
    }
  }

  OrderedLayers layers;
  layers.reserve(sample_count + tracks.size());
  // 占位样本单独存放，保证 layers 中的指针在调用 on_render() 前始终有效。
  std::vector<LayerSample> placeholders;
  placeholders.reserve(tracks.size());

  for (const TrackResult& track : tracks) {
    if (track.ok()) {
      for (const LayerSample& sample : track.samples()) {
        layers.push_back(&sample);
      }
      continue;
    }

    // missing 是「本 token 无素材」，不是失败；只有 failed 需要观测与占位。
    if (track.result.status != StageStatus::failed) {
      continue;
    }

    if (fallback_.failure_sink != nullptr) {
      fallback_.failure_sink->on_track_failure(
          token, TrackFailure{track.track, track.result.error});
    }

    if (fallback_.policy != FallbackPolicy::placeholder) {
      continue;
    }

    std::optional<LayerSample> sample = on_placeholder(token, track);
    if (sample.has_value()) {
      placeholders.push_back(std::move(*sample));
      layers.push_back(&placeholders.back());
    }
  }

  std::stable_sort(layers.begin(), layers.end(),
                   [](const LayerSample* lhs, const LayerSample* rhs) {
                     return layer_before(*lhs, *rhs);
                   });

  co_return co_await on_render(token, tracks, layers);
}

}  // namespace mediaflow::core
