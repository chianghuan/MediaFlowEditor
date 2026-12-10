// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 草稿加载与翻译（design D7）。
//
// 不产生中间文档模型：解析过程中的素材/轨道/片段视图只在 draft_loader.cpp 的栈上
// 存在，立即翻译为运行时产物。本头不包含 JSON 库类型；nlohmann/json.hpp 只在
// draft_loader.cpp 这一个 TU 内出现。
//
// 宽容策略（design D6）：JSON 语法错误、缺少 canvas 或 tracks 返回错误且不产生
// 部分产物；单个素材/轨道/片段的语义异常被跳过或归一化，并随产物返回 warning。
// 素材打开失败不丢片段：片段以 offline 标记保留在时间线上，维持总时长与后续
// 片段位置，但不产生素材请求。

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/timeline/timeline.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/draft/draft_path.hpp"

namespace mediaflow::draft {

using core::EffectParams;
using core::Expected;
using core::SourceId;
using core::Timeline;
using core::TrackId;

enum class TrackKind { video, audio };

// 一次加载的翻译产物，不是草稿文档模型。
struct LoadResult {
  Timeline timeline;
  // 草稿画布尺寸（像素）：播放合成固定按此尺寸出图。
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 成功打开的素材：草稿 asset id -> SourceId。打开失败的素材不在表中，
  // 其片段以 Clip::offline 标记保留。
  std::unordered_map<std::string, SourceId> assets;
  // 轨道 id 原值 -> 运行时 TrackId（32 位散列；冲突时按 id 字典序确定性探测）。
  std::unordered_map<std::string, TrackId> track_ids;
  std::unordered_map<TrackId, TrackKind> track_kinds;
  // tracks[] 原顺序，即界面回显顺序；下标即显示位置。
  std::vector<TrackId> track_order;
  EffectParams effect_params;
  // 非致命异常；不影响加载成功。
  std::vector<std::string> warnings;
};

// json 是完整草稿文本；paths 提供资源根与相对路径解析；opener 由宿主实现。
Expected<LoadResult> load_draft(std::string_view json, const PathResolver& paths,
                                AssetOpener& opener);

}  // namespace mediaflow::draft
