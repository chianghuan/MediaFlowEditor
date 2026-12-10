// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/track_join.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

#include "mediaflow/core/coroutine/when_all.hpp"

namespace mediaflow::core {

namespace {

// 子 token 共享父 token 的 id / epoch / 时间 / 速率 / 模式 / deadline，
// 只把活动轨道与素材请求收窄为本轨道，使各链仍按同一帧推进。
VideoToken sub_token_for(const VideoToken& token, TrackId track) {
  VideoToken sub = token;
  sub.active_tracks.assign(1, track);
  if (token.clip_plan) {
    sub.clips.clear();
    for (const ClipRequest& request : token.clips) {
      if (request.track == track) {
        sub.clips.push_back(request);
      }
    }
  }
  return sub;
}

}  // namespace

Task<std::vector<TrackResult>> join_tracks(VideoStage& owner, const std::vector<TrackId>& tracks,
                                           const VideoToken& token) {
  std::vector<TrackResult> results;
  results.reserve(tracks.size());
  // 控制面已解析过素材：未列出的轨道是「编辑语义无素材」，不是「暂时缺帧」。
  const VideoResult inactive =
      token.clip_plan ? VideoResult::no_material() : VideoResult::missing();
  for (TrackId track : tracks) {
    results.push_back(TrackResult{track, inactive});
  }

  const std::vector<VideoStage*>& inputs = owner.inputs();
  if (inputs.size() != tracks.size()) {
    for (TrackResult& result : results) {
      result.result = VideoResult::failed(StageError::invalid_flow);
    }
    co_return results;
  }

  // 扇出：只为活动轨道派生任务；未活动轨道保持 missing，不触碰其链。
  // 子 token 必须存活到 when_all 返回：Stage::execute 以 const VideoToken& 持有引用。
  std::vector<VideoToken> sub_tokens;
  std::vector<Task<VideoResult>> tasks;
  std::vector<std::size_t> task_slots;
  sub_tokens.reserve(tracks.size());
  tasks.reserve(tracks.size());
  task_slots.reserve(tracks.size());
  for (std::size_t index = 0; index < tracks.size(); ++index) {
    if (!track_is_active(token, tracks[index])) {
      continue;
    }
    sub_tokens.push_back(sub_token_for(token, tracks[index]));
    tasks.push_back(inputs[index]->execute(sub_tokens.back()));
    task_slots.push_back(index);
  }

  if (!tasks.empty()) {
    std::vector<VideoResult> joined = co_await when_all_on(owner.executor(), std::move(tasks));
    for (std::size_t index = 0; index < joined.size(); ++index) {
      results[task_slots[index]].result = std::move(joined[index]);
    }
  }

  co_return results;
}

}  // namespace mediaflow::core
