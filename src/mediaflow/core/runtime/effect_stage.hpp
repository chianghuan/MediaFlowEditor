// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// EffectStage：多轨结果的汇合与有序消费（design D4 / D8）。
//
// 派生类只实现 on_render()。基类固定执行：读取一次渲染参数版本 -> 等齐全部
// 轨道 -> 收集图层样本（只有帧的轨道在此物化为一个样本）-> 按
// (layer, track, clip_id) 全序排序 -> 调用 on_render()。读取点与排序都集中在
// 基类，避免参数被多个步骤各读一次，也避免渲染顺序随调度完成顺序漂移。
//
// tracks 的顺序必须与 inputs() 一致（FlowCompiler 按 TrackId 升序连接）。
// missing / failed 轨道不产生图层，但仍通过 tracks 参数传给 on_render()，
// 供派生类实现占位或失败观测；failed 轨道另经 TrackFailureSink 上报。

#include <optional>
#include <string_view>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/runtime/layer_sample.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/core/runtime/track_fallback.hpp"
#include "mediaflow/core/runtime/track_join.hpp"

namespace mediaflow::core {

// 按渲染全序排列的图层只读视图。指针指向本次 token 的汇合结果，只在
// on_render() 调用期间有效，不得保存。
using OrderedLayers = std::vector<const LayerSample*>;

class EffectStage : public VideoStage {
 public:
  // tracks 必须与后续连接的上游顺序一致；fallback 由装配期显式声明。
  // params 可为空：此时每拍快照为 nullptr，等价于全部使用单位变换。
  EffectStage(std::string_view name, Executor& executor, std::vector<TrackId> tracks,
              TrackFallbackConfig fallback = {},
              const EffectParamsVersion* params = nullptr);
  ~EffectStage() override = default;

  const std::vector<TrackId>& tracks() const noexcept { return tracks_; }

 protected:
  // 固定模板方法；派生类不应重写。
  Task<VideoResult> on_execute(const VideoToken& token) final;

  // 按全序串行消费图层。layers 已按 (layer, track, clip_id) 升序；三者完全
  // 相同时保持轨道顺序与轨道内产出顺序（连接顺序仅作 tie-break）。空列表
  // 表示本帧没有可合成样本，占位/空帧策略由派生类决定。
  // params 是本拍读取到的参数快照，生命周期覆盖整个调用；nullptr 表示单位变换。
  virtual Task<VideoResult> on_render(const VideoToken& token,
                                      const std::vector<TrackResult>& tracks,
                                      const OrderedLayers& layers,
                                      const EffectParams* params) = 0;

  // FallbackPolicy::placeholder 下为失败轨道取得占位样本。返回 nullopt 表示
  // 该轨道本帧不参与合成。layer/clip 由派生类填写，最终仍按全序排序。
  virtual std::optional<LayerSample> on_placeholder(const VideoToken& token,
                                                    const TrackResult& track);

 private:
  std::vector<TrackId> tracks_;
  TrackFallbackConfig fallback_;
  const EffectParamsVersion* params_version_ = nullptr;
};

}  // namespace mediaflow::core
