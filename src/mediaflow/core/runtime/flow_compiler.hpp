#pragma once

// 时间线 -> 运行时图的编译器（design: D3 图编译两阶段 / D4 多轨扇出与汇合）。
//
// 生命期与调用时机：
// 1. 首次构建发生在时间线就绪、请求开始播放或导出时；此后每次时间线结构变化
//    （新增/删除片段、轨道增删）再次调用 compile()，未受影响的轨道链与阶段实例
//    原样复用，不重建节点与解码资源。
// 2. 编译产物持久保存在编译器内；token 驱动的每帧解析不经过本类。
// 3. 编译只决定结构：每轨一条链，末端按 TrackId 升序汇入合成阶段，合成阶段为
//    唯一输出汇点。具体节点由工厂注入（属 video-decode-pipeline / video-compose-export）。

#include <cstddef>
#include <functional>
#include <vector>

#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::core {

// 一次编译或增量重建的变更摘要。
struct FlowUpdateResult {
  FlowError error = FlowError::none;
  std::vector<TrackId> tracks;     // 重建后的轨道，按 TrackId 升序
  std::size_t reused_tracks = 0;   // 沿用既有链的轨道数
  std::size_t created_tracks = 0;  // 新建链的轨道数
  std::size_t removed_tracks = 0;  // 移除链的轨道数
  Stage* compositor = nullptr;     // 合成阶段；首次构建失败时为 nullptr
  Stage* sink = nullptr;           // 汇点阶段；未提供汇点工厂时为 nullptr

  bool ok() const noexcept { return error == FlowError::none; }
};

class FlowCompiler {
 public:
  // 为一条轨道构建整条链；必须把新建阶段加入 builder，并返回链末端阶段。
  // 返回 nullptr 表示该轨道构建失败。
  using TrackChainFactory = std::function<Stage*(FlowBuilder& builder, TrackId track)>;

  // 构建合成阶段；tracks 为随后接入的轨道，保持升序，其顺序即连接顺序。
  // 返回 nullptr 表示合成阶段构建失败。
  using CompositorFactory = std::function<Stage*(FlowBuilder& builder, const std::vector<TrackId>& tracks)>;

  // 构建合成阶段的下游汇点（如预览呈现）；可为空。
  // 汇点只创建一次，编译时保证 合成 -> 汇点 的连接存在，并作为整图输出。
  using SinkFactory = std::function<Stage*(FlowBuilder& builder, Stage& compositor)>;

  FlowCompiler(TrackChainFactory track_factory, CompositorFactory compositor_factory,
               SinkFactory sink_factory = {});

  // 首次构建或按时间线结构增量重建。图实例保存在编译器内，跨调用复用。
  // 失败时仍保留编译器中已有的阶段，但不保证图可用；修正输入后可再次调用。
  FlowUpdateResult compile(const Timeline& timeline);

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
