#include "mediaflow/core/runtime/track_join.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

#include "mediaflow/core/coroutine/when_all.hpp"

namespace mediaflow::core {

namespace {

bool is_active(const Token& token, TrackId track) {
  if (token.active_tracks.empty()) {
    return true;
  }
  return std::find(token.active_tracks.begin(), token.active_tracks.end(), track) !=
         token.active_tracks.end();
}

// 子 token 共享父 token 的 id / epoch / 时间 / 速率 / 模式 / deadline，
// 只把活动轨道收窄为本轨道，使各链仍按同一帧推进。
Token sub_token_for(const Token& token, TrackId track) {
  Token sub = token;
  sub.active_tracks.assign(1, track);
  return sub;
}

}  // namespace

Task<std::vector<TrackResult>> join_tracks(Stage& owner, const std::vector<TrackId>& tracks,
                                           const Token& token) {
  std::vector<TrackResult> results;
  results.reserve(tracks.size());
  for (TrackId track : tracks) {
    results.push_back(TrackResult{track, StageResult::missing()});
  }

  const std::vector<Stage*>& inputs = owner.inputs();
  if (inputs.size() != tracks.size()) {
    for (TrackResult& result : results) {
      result.result = StageResult::failed(StageError::invalid_flow);
    }
    co_return results;
  }

  // 扇出：只为活动轨道派生任务；未活动轨道保持 missing，不触碰其链。
  // 子 token 必须存活到 when_all 返回：Stage::execute 以 const Token& 持有引用。
  std::vector<Token> sub_tokens;
  std::vector<Task<StageResult>> tasks;
  std::vector<std::size_t> task_slots;
  sub_tokens.reserve(tracks.size());
  tasks.reserve(tracks.size());
  task_slots.reserve(tracks.size());
  for (std::size_t index = 0; index < tracks.size(); ++index) {
    if (!is_active(token, tracks[index])) {
      continue;
    }
    sub_tokens.push_back(sub_token_for(token, tracks[index]));
    tasks.push_back(inputs[index]->execute(sub_tokens.back()));
    task_slots.push_back(index);
  }

  if (!tasks.empty()) {
    std::vector<StageResult> joined = co_await when_all_on(owner.executor(), std::move(tasks));
    for (std::size_t index = 0; index < joined.size(); ++index) {
      results[task_slots[index]].result = std::move(joined[index]);
    }
  }

  co_return results;
}

}  // namespace mediaflow::core
