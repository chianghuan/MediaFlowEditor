// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FrameGraphExecutor：每帧 RenderPlan 的 pull-based 协程 DAG 执行器。
//
// 核心契约：
// 1. O(1) 帧内共享缓存（std::vector<NodeEvalSlot>，下标即 NodeId）：
//    - 支持任意多 Outlet（NodeOutputs::ports[port]）；
//    - 1-to-N 扇出并发拉取同一 NodeId 时，首达者执行一次算子，其余等待者挂起在同槽位，
//      完成后零拷贝共享同一份 FrameRef（引用计数 +1），严格杜绝重算；
// 2. 跨执行器调度：每个节点通过 IRenderNodeEvaluator::executor_for(node) 声明归属执行器
//    （如 ClipDecodeOp 跑在对应 ClipSession 专属 decode strand，GPU 算子跑在 mf-vk-gpu）；
// 3. 零泄漏：整帧结束退出 execute_render_plan() 后，帧内缓存整体析构，所有中间纹理
//    FrameRef 自动归零回 FrameBufferPool。

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/core/runtime/stage_result.hpp"
#include "mediaflow/core/runtime/video_result.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

// 单个 RenderNode 的多端口输出载荷。
struct NodeOutputs {
  StageStatus status = StageStatus::missing;
  StageError error = StageError::none;
  // ports[port] 为第 port 个输出口的帧载荷（支持 output_count >= 1）。
  std::vector<FrameRef> ports;

  static NodeOutputs single(FrameRef frame) {
    NodeOutputs out;
    out.status = StageStatus::ok;
    out.ports.push_back(std::move(frame));
    return out;
  }

  static NodeOutputs multi(std::vector<FrameRef> frames) {
    NodeOutputs out;
    out.status = StageStatus::ok;
    out.ports = std::move(frames);
    return out;
  }

  static NodeOutputs status_only(StageStatus st, StageError err = StageError::none) {
    NodeOutputs out;
    out.status = st;
    out.error = err;
    return out;
  }

  static NodeOutputs cancelled() { return status_only(StageStatus::cancelled); }
  static NodeOutputs skipped() { return status_only(StageStatus::skipped); }
  static NodeOutputs missing() { return status_only(StageStatus::missing); }
  static NodeOutputs no_material() { return status_only(StageStatus::no_material); }
  static NodeOutputs failed(StageError err = StageError::execution_failed) {
    return status_only(StageStatus::failed, err);
  }
};

// 节点输入项：由 FrameGraphExecutor 按 RenderNode::inputs 拉齐后按序传入算子。
struct EvaluatedInput {
  StageStatus status = StageStatus::missing;
  StageError error = StageError::none;
  FrameRef frame;
};

// 算子执行后端抽象：将纯数据 RenderNode 映射到具体解码 / GPU / CPU 执行逻辑。
class IRenderNodeEvaluator {
 public:
  virtual ~IRenderNodeEvaluator() = default;

  // 返回该节点应在哪个执行器上执行（如 ClipDecodeOp 返回该 ClipSession 的 decode strand，
  // GPU 算子返回 mf-vk-gpu）。
  virtual Executor& executor_for(const RenderNode& node) noexcept = 0;

  // 执行单个节点算子（调用前已切到 executor_for(node)，且 inputs 已与 node.inputs 一一对齐）。
  virtual Task<NodeOutputs> evaluate(const RenderNode& node,
                                     const std::vector<EvaluatedInput>& inputs,
                                     const VideoToken& token) = 0;
};

// 执行一整帧 RenderPlan（从 plan.root 拉模式并发求值，返回根节点 port 0 结果）。
Task<VideoResult> execute_render_plan(const RenderPlan& plan, const VideoToken& token,
                                      IRenderNodeEvaluator& evaluator, Executor& caller_executor,
                                      const Metrics* metrics = nullptr);

}  // namespace mediaflow::core
