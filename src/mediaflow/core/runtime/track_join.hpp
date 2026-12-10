// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 多轨扇出与 join 汇合（design D4）。
//
// 下游阶段（合成/效果）把同一个 token 扇出给所有活动轨道链：每条轨道拿到
// 共享 id / epoch / timeline_ts / deadline 的子 token，各链作为独立协程在
// 各自执行器上推进；汇合用 when_all 等待全部结果，再按 tracks 顺序返回，
// 因此结果顺序与完成顺序无关。
//
// 活动轨道取自 token.active_tracks；为空表示「全部已编译轨道」。未列出的
// 轨道不执行链，直接返回 missing（无素材轨道短路，不阻塞其他轨道）。

#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"

namespace mediaflow::core {

// 单条轨道的汇合结果：track 与 result.samples（0..kMaxLayerSamples 个样本）。
struct TrackResult {
  TrackId track = 0;
  VideoResult result;

  bool ok() const noexcept { return result.status == StageStatus::ok; }
  const std::vector<LayerSample>& samples() const noexcept { return result.samples; }
};

// owner.inputs() 与 tracks 一一对应（编译器按 TrackId 升序连接）。
// 必须在 owner 所属执行器上调用；返回顺序与 tracks 一致，长度也等于 tracks。
Task<std::vector<TrackResult>> join_tracks(VideoStage& owner, const std::vector<TrackId>& tracks,
                                           const VideoToken& token);

}  // namespace mediaflow::core
