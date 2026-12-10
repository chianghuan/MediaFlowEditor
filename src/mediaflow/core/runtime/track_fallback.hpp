// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 缺失/失败结果语义与占位策略（design D4 / runtime-stream-core 5.7）。
//
// VideoResult 的 missing / failed 是两种不同语义：
// - missing：该轨道在本 token 没有素材（含未激活轨道），不是错误；
// - failed：该轨道执行失败，必须可被上层观测，但不得导致整帧丢弃。
//
// 占位策略由节点在编译/装配期显式声明，而不是读取全局状态或 output_kind：
// - skip：失败轨道不产生图层，由合成层决定空帧/背景；
// - placeholder：调用 EffectStage::on_placeholder() 取得占位样本后再参与排序。

#include <cstdint>

#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/runtime/video_result.hpp"

namespace mediaflow::core {

enum class FallbackPolicy {
  skip,
  placeholder,
};

struct TrackFailure {
  TrackId track = 0;
  StageError error = StageError::none;
};

// 失败观测端。在 EffectStage 所属执行器上同步调用，实现不得阻塞。
class TrackFailureSink {
 public:
  virtual ~TrackFailureSink() = default;

  virtual void on_track_failure(const VideoToken& token, const TrackFailure& failure) = 0;
};

struct TrackFallbackConfig {
  FallbackPolicy policy = FallbackPolicy::skip;
  TrackFailureSink* failure_sink = nullptr;
};

}  // namespace mediaflow::core
