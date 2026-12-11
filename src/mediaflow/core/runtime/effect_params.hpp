// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Effect 参数版本（design D8/D9）。
//
// - EffectParams 以 (track, clip) 为键，保存片段的渲染期参数；几何沿用
//   LayerTransform 的像素制约定（scale = 目标像素 / 源像素，translate = 目标像素）。
//   当前只有 transform，后续 EffectSDK 的整套特效模型也从这里进入。
// - EffectParamsVersion 是控制面持有、RenderPlan 构建器每拍取用一次的版本源。未发布或
//   发布 nullptr 表示「全部片段使用单位变换」。
// - 参数不进入 Clip，也不由各节点各自读取：在每拍入口 acquire()
//   一次，已取得的快照由使用方持有，换版本不影响其生命周期。

#include <cstddef>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/request.hpp"  // TrackId / ClipId

namespace mediaflow::core {

// 图层变换参数：默认恒等；几何语义为像素制（scale = 目标像素 / 源像素，translate = 目标像素）。
struct LayerTransform {
  double scale_x = 1.0;
  double scale_y = 1.0;
  double translate_x = 0.0;
  double translate_y = 0.0;
};

class EffectParams {
 public:
  struct Entry {
    TrackId track = 0;
    ClipId clip = 0;
    LayerTransform transform;
  };

  // 组装期填充；发布后不得再通过共享指针修改。
  void set(TrackId track, ClipId clip, LayerTransform transform) {
    for (Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        entry.transform = transform;
        return;
      }
    }
    entries_.push_back(Entry{track, clip, transform});
  }

  // 未覆盖的键返回 nullptr，调用方按单位变换处理。
  const LayerTransform* find(TrackId track, ClipId clip) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return &entry.transform;
      }
    }
    return nullptr;
  }

  std::size_t size() const noexcept { return entries_.size(); }

 private:
  std::vector<Entry> entries_;
};

class EffectParamsVersion {
 public:
  using Snapshot = std::shared_ptr<const EffectParams>;

  // 原子替换当前版本；传 nullptr 等价于「无参数」。旧快照由持有方继续保活。
  void publish(Snapshot params) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(params);
  }

  Snapshot acquire() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
  }

 private:
  mutable std::mutex mutex_;
  Snapshot current_;
};

}  // namespace mediaflow::core
