// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 时间线 -> 运行时图的编译器（design: D3 图编译两阶段 / D4 多轨扇出与汇合）。
//
// 生命期与调用时机：
// 1. 首次构建发生在时间线就绪、Token 开始播放或导出时；此后每次时间线结构变化
//    （新增/删除片段、轨道增删）再次调用 compile()，未受影响的轨道链与阶段实例
//    原样复用，不重建节点与解码资源。
// 2. 编译产物持久保存在编译器内；Token 驱动的每帧解析不经过本类。
// 3. 编译只决定结构：每轨一条链，末端按 TrackId 升序汇入合成阶段，合成阶段为
//    唯一输出汇点。具体节点由工厂注入（属 video-decode-pipeline / video-compose-export）。

#include <algorithm>
#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::core {

// 一次编译或增量重建的变更摘要。
template <class TokenT, class Result>
struct BasicFlowUpdateResult {
  using Stage = BasicStage<TokenT, Result>;

  FlowError error = FlowError::none;
  std::vector<TrackId> tracks;     // 重建后的轨道，按 TrackId 升序
  std::size_t reused_tracks = 0;   // 沿用既有链的轨道数
  std::size_t created_tracks = 0;  // 新建链的轨道数
  std::size_t removed_tracks = 0;  // 移除链的轨道数
  Stage* compositor = nullptr;     // 合成阶段；首次构建失败时为 nullptr
  Stage* sink = nullptr;           // 汇点阶段；未提供汇点工厂时为 nullptr

  bool ok() const noexcept { return error == FlowError::none; }
};

template <class TokenT, class Result>
class BasicFlowCompiler {
 public:
  using Flow = BasicFlow<TokenT, Result>;
  using Builder = BasicFlowBuilder<TokenT, Result>;
  using Stage = BasicStage<TokenT, Result>;
  using UpdateResult = BasicFlowUpdateResult<TokenT, Result>;
  using BuildResult = BasicFlowBuildResult<TokenT, Result>;

  // 为一条轨道构建整条链；必须把新建阶段加入 builder，并返回链末端阶段。
  // 返回 nullptr 表示该轨道构建失败。
  using TrackChainFactory = std::function<Stage*(Builder& builder, TrackId track)>;

  // 构建合成阶段；tracks 为随后接入的轨道，保持升序，其顺序即连接顺序。
  // 返回 nullptr 表示合成阶段构建失败。
  using CompositorFactory =
      std::function<Stage*(Builder& builder, const std::vector<TrackId>& tracks)>;

  // 构建合成阶段的下游汇点（如预览呈现）；可为空。
  // 汇点只创建一次，编译时保证 合成 -> 汇点 的连接存在，并作为整图输出。
  using SinkFactory = std::function<Stage*(Builder& builder, Stage& compositor)>;

  BasicFlowCompiler(TrackChainFactory track_factory, CompositorFactory compositor_factory,
                    SinkFactory sink_factory = {})
      : track_factory_(std::move(track_factory)),
        compositor_factory_(std::move(compositor_factory)),
        sink_factory_(std::move(sink_factory)) {}

  // 首次构建或按时间线结构增量重建。图实例保存在编译器内，跨调用复用。
  // 失败时仍保留编译器中已有的阶段，但不保证图可用；修正输入后可再次调用。
  UpdateResult compile(const Timeline& timeline) {
    const std::vector<TrackId> tracks = timeline_tracks(timeline);

    UpdateResult result;
    result.tracks = tracks;
    result.compositor = compositor_;

    if (!track_factory_ || !compositor_factory_) {
      result.error = FlowError::unknown_stage;
      return result;
    }

    Builder builder(std::move(flow_));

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

    // 3. 轨道集合变化时重建合成与汇点：EffectStage 的等待/排序绑定构造时的轨道
    //    列表，复用旧实例会丢新增轨道。轨道集合不变时两者都原样复用。
    if (compositor_ != nullptr && tracks != compositor_tracks_) {
      if (sink_ != nullptr) {
        builder.flow().remove_stage(*sink_);
        sink_ = nullptr;
      }
      builder.flow().remove_stage(*compositor_);
      compositor_ = nullptr;
    }

    if (compositor_ == nullptr && result.error == FlowError::none) {
      compositor_ = compositor_factory_(builder, tracks);
      compositor_tracks_ = tracks;
      if (compositor_ == nullptr) {
        result.error = FlowError::unknown_stage;
      }
    }

    // 汇点只建一次；合成重建后需要重新创建并重连。
    if (sink_ == nullptr && sink_factory_ && compositor_ != nullptr &&
        result.error == FlowError::none) {
      sink_ = sink_factory_(builder, *compositor_);
      if (sink_ == nullptr) {
        result.error = FlowError::unknown_stage;
      } else if (const FlowError error = builder.connect(*compositor_, *sink_);
                 error != FlowError::none) {
        result.error = error;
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
      } else if (Stage* output = sink_ != nullptr ? sink_ : compositor_;
                 builder.set_output(*output) != FlowError::none) {
        result.error = FlowError::unknown_stage;
      }
    }

    BuildResult built = builder.build();
    flow_ = std::move(built.flow);
    if (result.error == FlowError::none) {
      result.error = built.error;
    }
    chains_ = std::move(next_chains);
    result.compositor = compositor_;
    result.sink = sink_;
    return result;
  }

  // 在不销毁任何既有轨道链（Reader/Decoder/ColorConvert/Upload）和合成阶段的前提下，
  // 仅原位替换末端汇点（供 Preview <-> Export retarget 热切换 Sink 使用）。
  FlowError replace_sink(SinkFactory next_sink_factory) {
    sink_factory_ = std::move(next_sink_factory);
    if (compositor_ == nullptr) {
      return FlowError::none;
    }

    Builder builder(std::move(flow_));
    if (sink_ != nullptr) {
      builder.flow().remove_stage(*sink_);
      sink_ = nullptr;
    }

    FlowError error = FlowError::none;
    if (sink_factory_) {
      sink_ = sink_factory_(builder, *compositor_);
      if (sink_ == nullptr) {
        error = FlowError::unknown_stage;
      } else {
        error = builder.connect(*compositor_, *sink_);
      }
    }

    if (error == FlowError::none) {
      Stage* output = sink_ != nullptr ? sink_ : compositor_;
      error = builder.set_output(*output);
    }

    BuildResult built = builder.build();
    flow_ = std::move(built.flow);
    return error != FlowError::none ? error : built.error;
  }

  Flow& flow() noexcept { return flow_; }
  const Flow& flow() const noexcept { return flow_; }
  Stage* compositor() const noexcept { return compositor_; }
  Stage* sink() const noexcept { return sink_; }

 private:
  // 一条轨道链的复用单元：末端阶段 + 本链创建的全部阶段（用于整体移除）。
  struct TrackChain {
    TrackId track = 0;
    Stage* terminal = nullptr;
    std::vector<Stage*> stages;
  };

  // 时间线上存在片段的轨道，按 TrackId 升序去重。
  // 离线片段的素材不可用，不参与建链；整轨都离线的轨道不会出现在结果中。
  static std::vector<TrackId> timeline_tracks(const Timeline& timeline) {
    std::vector<TrackId> tracks;
    tracks.reserve(timeline.clips().size());
    for (const Clip& clip : timeline.clips()) {
      if (!clip.offline) {
        tracks.push_back(clip.track);
      }
    }
    std::sort(tracks.begin(), tracks.end());
    tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
    return tracks;
  }

  static bool contains_track(const std::vector<TrackId>& tracks, TrackId track) {
    return std::binary_search(tracks.begin(), tracks.end(), track);
  }

  TrackChainFactory track_factory_;
  CompositorFactory compositor_factory_;
  SinkFactory sink_factory_;
  Flow flow_;
  Stage* compositor_ = nullptr;
  Stage* sink_ = nullptr;
  // 合成阶段构建时的轨道集合；轨道集合变化时需要重建合成/汇点，
  // 因为 EffectStage 的等待与图层排序都绑定构造时的轨道列表。
  std::vector<TrackId> compositor_tracks_;
  std::vector<TrackChain> chains_;
};

}  // namespace mediaflow::core
