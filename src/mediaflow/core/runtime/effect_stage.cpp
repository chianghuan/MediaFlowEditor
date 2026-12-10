// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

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

// 本拍片段计划里该轨道的请求；没有计划或轨道无素材时返回 nullptr。
// 转场重叠时同一轨道会有两个请求，物化只服务「一轨一帧」，取第一个即可。
const ClipRequest* find_clip(const VideoToken& token, TrackId track) noexcept {
  for (const ClipRequest& request : token.clips) {
    if (request.track == track) {
      return &request;
    }
  }
  return nullptr;
}

}  // namespace

EffectStage::EffectStage(std::string_view name, Executor& executor, std::vector<TrackId> tracks,
                         TrackFallbackConfig fallback, const EffectParamsVersion* params)
    : VideoStage(name, executor),
      tracks_(std::move(tracks)),
      fallback_(fallback),
      params_version_(params) {}

std::optional<LayerSample> EffectStage::on_placeholder(const VideoToken&, const TrackResult&) {
  return std::nullopt;
}

Task<VideoResult> EffectStage::on_execute(const VideoToken& token) {
  if (inputs().size() != tracks_.size()) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }

  // 全链唯一的参数读取点：本拍所有图层共用这一份快照，后续不再回读版本源。
  const EffectParamsVersion::Snapshot params =
      params_version_ != nullptr ? params_version_->acquire() : EffectParamsVersion::Snapshot{};

  // 记录等齐上游所有轨道的时间，使观测指标能区分 compositor 自身耗时与上游耗时。
  PhaseTimer upstream(metrics());
  const std::vector<TrackResult> tracks = co_await join_tracks(*this, tracks_, token);
  upstream.record(WaitPhase::upstream, name(), token.context);
  // 等齐轨道期间可能被 seek 作废：直接放弃排序与合成，避免为过期帧消耗算力。
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  // 播放态严重迟到或所有活动轨道已早停跳过：省去多轨合成算力，尽快归还槽位。
  if (token.expired_for_playback()) {
    co_return VideoResult::skipped();
  }
  bool any_skipped = false;
  bool any_non_skipped_active = false;
  for (const TrackResult& track : tracks) {
    if (track.result.status == StageStatus::skipped) {
      any_skipped = true;
    } else if (track.result.status != StageStatus::no_material) {
      any_non_skipped_active = true;
    }
  }
  if (any_skipped && !any_non_skipped_active) {
    co_return VideoResult::skipped();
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
  // 只有帧、没有样本的轨道在此物化；同样需要稳定地址。
  std::vector<LayerSample> materialized;
  materialized.reserve(tracks.size());

  for (const TrackResult& track : tracks) {
    if (track.ok()) {
      if (track.samples().empty()) {
        // 轨道链止于上传时只产出帧：补齐 track/clip/layer，交给渲染侧统一处理。
        if (track.result.frame.valid()) {
          LayerSample sample;
          sample.frame = track.result.frame;
          sample.track = track.track;
          if (const ClipRequest* request = find_clip(token, track.track); request != nullptr) {
            sample.clip = request->clip_id;
            sample.layer = request->layer;
          }
          materialized.push_back(std::move(sample));
          layers.push_back(&materialized.back());
        }
        continue;
      }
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

  co_return co_await on_render(token, tracks, layers, params.get());
}

}  // namespace mediaflow::core
