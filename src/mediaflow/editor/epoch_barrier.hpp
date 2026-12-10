// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 播放代次屏障（design D5）。
//
// seek/变速/停止发布新代次后，必须先让全图停发旧请求并把 Source 物理定位到新
// 目标，再由各消费者做本地重置，最后才允许新代次开始发放。顺序固定为：
//
//   1. quiesce(epoch, target)：参与者停发新请求、作废旧代次结果（不碰 reader）；
//   2. Source 定位：由组合根注入的 SourcePositioner 逐 Source 执行一次
//      abort + 物理定位（每个 Source 最多一次 seek）；
//   3. reset_local(epoch, target)：参与者清理本地 demux/解码/缓存状态，
//      禁止再次 seek/flush reader（Source 已在第 2 步定位）；
//   4. resume(epoch)：允许参与者恢复请求发放。
//
// 重复事件不提前恢复：屏障执行期间再次 run 会被拒绝，且不会调用任何阶段。
// 任一步失败即中止后续阶段（不会调用 resume），调用方负责把播放状态收敛到
// 暂停/停止。

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "mediaflow/core/error.hpp"

namespace mediaflow::editor {

class FlowEpochParticipant {
 public:
  virtual ~FlowEpochParticipant() = default;

  // 停发新请求并作废旧代次结果；不得操作 Source。
  virtual void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) = 0;

  // Source 已定位后的本地重置；不得再次 seek/flush reader。
  virtual core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) = 0;

  // 新代次可以开始发放。
  virtual void resume(std::uint64_t epoch) = 0;
};

struct FlowEpochBarrierStats {
  std::uint64_t runs = 0;
  std::uint64_t failures = 0;
  // 屏障执行期间到达的重复事件数。
  std::uint64_t rejections = 0;
};

class FlowEpochBarrier {
 public:
  // 逐 Source 定位：epoch 用于标识新代次，target 是时间线落点；
  // 实现方负责把时间线落点映射到各 Source 的素材时刻。
  using SourcePositioner =
      std::function<core::Status(std::uint64_t epoch, std::chrono::nanoseconds target)>;

  FlowEpochBarrier() = default;

  FlowEpochBarrier(const FlowEpochBarrier&) = delete;
  FlowEpochBarrier& operator=(const FlowEpochBarrier&) = delete;

  void add_participant(FlowEpochParticipant* participant);
  void set_source_positioner(SourcePositioner positioner);

  // 按固定阶段执行一次屏障。running 期间的重复调用返回 not_ready，
  // 且不触碰任何参与者（避免旧事件把新代次提前恢复）。
  core::Status run(std::uint64_t epoch, std::chrono::nanoseconds target);

  bool running() const noexcept;
  FlowEpochBarrierStats stats() const noexcept;

 private:
  mutable std::mutex mutex_;
  std::vector<FlowEpochParticipant*> participants_;
  SourcePositioner positioner_;
  bool running_ = false;
  FlowEpochBarrierStats stats_;
};

}  // namespace mediaflow::editor
