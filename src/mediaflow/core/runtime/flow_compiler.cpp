#include "mediaflow/core/runtime/flow_compiler.hpp"

#include <algorithm>
#include <utility>

namespace mediaflow::core {

namespace {

// 时间线上存在片段的轨道，按 TrackId 升序去重。
// 不按某一时刻查询：片段可以先后出现在不同时间段，但轨道链必须一条且持久。
std::vector<TrackId> timeline_tracks(const Timeline& timeline) {
  std::vector<TrackId> tracks;
  tracks.reserve(timeline.clips().size());
  for (const Clip& clip : timeline.clips()) {
    tracks.push_back(clip.track);
  }
  std::sort(tracks.begin(), tracks.end());
  tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
  return tracks;
}

bool contains_track(const std::vector<TrackId>& tracks, TrackId track) {
  return std::binary_search(tracks.begin(), tracks.end(), track);
}

}  // namespace

FlowCompiler::FlowCompiler(TrackChainFactory track_factory, CompositorFactory compositor_factory)
    : track_factory_(std::move(track_factory)), compositor_factory_(std::move(compositor_factory)) {}

FlowUpdateResult FlowCompiler::compile(const Timeline& timeline) {
  const std::vector<TrackId> tracks = timeline_tracks(timeline);

  FlowUpdateResult result;
  result.tracks = tracks;
  result.compositor = compositor_;

  if (!track_factory_ || !compositor_factory_) {
    result.error = FlowError::unknown_stage;
    return result;
  }

  FlowBuilder builder(std::move(flow_));

  // 1. 丢弃已不存在的轨道链：仅释放这些阶段，其余阶段与连接保持原样。
  std::vector<TrackChain> retained;
  retained.reserve(chains_.size());
  for (const TrackChain& chain : chains_) {
    if (contains_track(tracks, chain.track)) {
      retained.push_back(chain);
      continue;
    }
    for (Stage* stage : chain.stages) {
      builder.flow().remove_stage(*stage);
    }
    ++result.removed_tracks;
  }

  // 2. 按轨道升序复用既有链，只为新增轨道调用工厂。
  std::vector<TrackChain> next_chains;
  next_chains.reserve(tracks.size());
  for (TrackId track : tracks) {
    const auto existing =
        std::find_if(retained.begin(), retained.end(),
                     [track](const TrackChain& chain) { return chain.track == track; });
    if (existing != retained.end()) {
      next_chains.push_back(*existing);
      ++result.reused_tracks;
      continue;
    }
    if (result.error != FlowError::none) {
      continue;  // 前一条链创建失败后不再继续建链
    }

    const std::size_t before = builder.flow().stage_count();
    Stage* terminal = track_factory_(builder, track);
    if (terminal == nullptr) {
      // 回收失败工厂可能已加入的阶段，避免留下无主阶段。
      std::vector<Stage*> added;
      for (std::size_t index = before; index < builder.flow().stage_count(); ++index) {
        added.push_back(builder.flow().stages()[index].get());
      }
      for (Stage* stage : added) {
        builder.flow().remove_stage(*stage);
      }
      result.error = FlowError::unknown_stage;
      continue;
    }

    TrackChain chain;
    chain.track = track;
    chain.terminal = terminal;
    for (std::size_t index = before; index < builder.flow().stage_count(); ++index) {
      chain.stages.push_back(builder.flow().stages()[index].get());
    }
    next_chains.push_back(std::move(chain));
    ++result.created_tracks;
  }

  // 3. 合成阶段首次创建，之后复用；空时间线也保留单一汇点。
  if (compositor_ == nullptr && result.error == FlowError::none) {
    compositor_ = compositor_factory_(builder, tracks);
    if (compositor_ == nullptr) {
      result.error = FlowError::unknown_stage;
    }
  }

  // 4. 仅重接合成阶段的输入：阶段实例不变，顺序始终按轨道升序。
  if (compositor_ != nullptr && result.error == FlowError::none) {
    std::vector<Stage*> terminals;
    terminals.reserve(next_chains.size());
    for (const TrackChain& chain : next_chains) {
      terminals.push_back(chain.terminal);
    }
    if (const FlowError error = builder.flow().set_inputs(*compositor_, terminals);
        error != FlowError::none) {
      result.error = error;
    } else if (const FlowError output_error = builder.set_output(*compositor_);
               output_error != FlowError::none) {
      result.error = output_error;
    }
  }

  FlowBuildResult built = builder.build();
  flow_ = std::move(built.flow);
  if (result.error == FlowError::none) {
    result.error = built.error;
  }
  chains_ = std::move(next_chains);
  result.compositor = compositor_;
  return result;
}

}  // namespace mediaflow::core
