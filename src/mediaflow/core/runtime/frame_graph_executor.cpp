// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/frame_graph_executor.hpp"

#include <coroutine>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/when_all.hpp"
#include "mediaflow/core/runtime/run_on.hpp"

namespace mediaflow::core {
namespace {

struct EvalWaiter {
  std::coroutine_handle<> handle{};
  Executor* executor = nullptr;
};

struct NodeEvalSlot {
  enum class State : std::uint8_t {
    idle = 0,
    in_flight,
    done,
  };

  std::mutex mutex;
  State state = State::idle;
  NodeOutputs outputs;
  std::vector<EvalWaiter> waiters;
};

struct FrameEvalContext {
  FrameEvalContext(const RenderPlan& p, const VideoToken& t, IRenderNodeEvaluator& eval,
                   const Metrics* m)
      : plan(p), token(t), evaluator(eval), metrics(m), slots(p.nodes.size()) {}

  const RenderPlan& plan;
  const VideoToken& token;
  IRenderNodeEvaluator& evaluator;
  const Metrics* metrics = nullptr;
  std::vector<NodeEvalSlot> slots;
};

// 等待同帧内另一个正在计算同一 NodeId 的协程完成，完成后切回 resume_executor。
class SlotWaitAwaiter {
 public:
  SlotWaitAwaiter(NodeEvalSlot& slot, Executor& resume_executor) noexcept
      : slot_(slot), resume_executor_(resume_executor) {}

  bool await_ready() noexcept {
    std::lock_guard<std::mutex> lock(slot_.mutex);
    return slot_.state == NodeEvalSlot::State::done;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    std::lock_guard<std::mutex> lock(slot_.mutex);
    if (slot_.state == NodeEvalSlot::State::done) {
      return false;
    }
    slot_.waiters.push_back(EvalWaiter{handle, &resume_executor_});
    return true;
  }

  void await_resume() const noexcept {}

 private:
  NodeEvalSlot& slot_;
  Executor& resume_executor_;
};

std::string_view op_metric_name(const RenderOp& op) noexcept {
  return std::visit(
      [](const auto& value) -> std::string_view {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ClipDecodeOp>) return "fg.decode";
        if constexpr (std::is_same_v<T, ImageLoadOp>) return "fg.image";
        if constexpr (std::is_same_v<T, ColorNormalizeOp>) return "fg.color";
        if constexpr (std::is_same_v<T, EffectOp>) return "fg.effect";
        if constexpr (std::is_same_v<T, TransitionOp>) return "fg.transition";
        if constexpr (std::is_same_v<T, MaskApplyOp>) return "fg.mask";
        if constexpr (std::is_same_v<T, CompositorOp>) return "fg.compositor";
      },
      op);
}

EvaluatedInput extract_port(const NodeOutputs& outputs, PortIndex port) {
  EvaluatedInput in;
  in.status = outputs.status;
  in.error = outputs.error;
  if (outputs.status == StageStatus::ok) {
    if (port < outputs.ports.size()) {
      in.frame = outputs.ports[port];
    } else {
      in.status = StageStatus::failed;
      in.error = StageError::invalid_flow;
    }
  }
  return in;
}

Task<EvaluatedInput> eval_port(std::shared_ptr<FrameEvalContext> ctx, PortRef ref,
                               Executor& caller_executor) {
  if (ctx->token.cancelled()) {
    co_return EvaluatedInput{StageStatus::cancelled, StageError::none, {}};
  }
  if (ref.node >= ctx->plan.nodes.size()) {
    co_return EvaluatedInput{StageStatus::failed, StageError::invalid_flow, {}};
  }

  NodeEvalSlot& slot = ctx->slots[ref.node];
  bool become_owner = false;
  {
    std::lock_guard<std::mutex> lock(slot.mutex);
    if (slot.state == NodeEvalSlot::State::done) {
      co_return extract_port(slot.outputs, ref.port);
    }
    if (slot.state == NodeEvalSlot::State::idle) {
      slot.state = NodeEvalSlot::State::in_flight;
      become_owner = true;
    }
  }

  if (!become_owner) {
    co_await SlotWaitAwaiter(slot, caller_executor);
    co_return extract_port(slot.outputs, ref.port);
  }

  const RenderNode& node = ctx->plan.nodes[ref.node];
  Executor& target_exec = ctx->evaluator.executor_for(node);
  NodeOutputs produced = NodeOutputs::cancelled();

  if (!ctx->token.cancelled()) {
    std::vector<EvaluatedInput> inputs;
    inputs.reserve(node.inputs.size());
    if (node.inputs.size() == 1) {
      inputs.push_back(co_await await_on(
          target_exec, eval_port(ctx, node.inputs[0], target_exec)));
    } else if (node.inputs.size() > 1) {
      std::vector<Task<EvaluatedInput>> upstream_tasks;
      upstream_tasks.reserve(node.inputs.size());
      for (const PortRef& in_ref : node.inputs) {
        upstream_tasks.push_back(eval_port(ctx, in_ref, target_exec));
      }
      inputs = co_await when_all_on(target_exec, std::move(upstream_tasks));
    }

    if (ctx->token.cancelled()) {
      produced = NodeOutputs::cancelled();
    } else {
      produced = co_await run_on<NodeOutputs>(
          target_exec, ctx->token, op_metric_name(node.op), ctx->metrics,
          [&]() { return ctx->evaluator.evaluate(node, inputs, ctx->token); });
    }
  }

  // 发布结果并唤醒所有挂起在本节点上的扇出等待者（无论成功/失败/取消必唤醒，杜绝挂死）。
  std::vector<EvalWaiter> waiters_to_wake;
  {
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.outputs = std::move(produced);
    slot.state = NodeEvalSlot::State::done;
    waiters_to_wake.swap(slot.waiters);
  }
  for (const EvalWaiter& w : waiters_to_wake) {
    if (w.executor != nullptr && w.handle) {
      w.executor->post(w.handle);
    }
  }

  co_return extract_port(slot.outputs, ref.port);
}

}  // namespace

Task<VideoResult> execute_render_plan(const RenderPlan& plan, const VideoToken& token,
                                      IRenderNodeEvaluator& evaluator, Executor& caller_executor,
                                      const Metrics* metrics) {
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  if (plan.empty()) {
    co_return VideoResult::no_material();
  }
  if (!validate_render_plan(plan)) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }

  auto ctx = std::make_shared<FrameEvalContext>(plan, token, evaluator, metrics);
  EvaluatedInput root_out =
      co_await await_on(caller_executor, eval_port(ctx, PortRef{plan.root, 0}, caller_executor));
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }
  switch (root_out.status) {
    case StageStatus::ok:
      co_return VideoResult::success(std::move(root_out.frame));
    case StageStatus::missing:
      co_return VideoResult::missing();
    case StageStatus::no_material:
      co_return VideoResult::no_material();
    case StageStatus::skipped:
      co_return VideoResult::skipped();
    case StageStatus::cancelled:
      co_return VideoResult::cancelled();
    case StageStatus::end_of_stream:
      co_return VideoResult::end_of_stream();
    case StageStatus::end_of_file:
      co_return VideoResult::end_of_file();
    case StageStatus::failed:
      co_return VideoResult::failed(root_out.error);
  }
  co_return VideoResult::failed(StageError::execution_failed);
}

}  // namespace mediaflow::core
