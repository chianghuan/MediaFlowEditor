// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/epoch_barrier.hpp"

#include <utility>

namespace mediaflow::editor {

void FlowEpochBarrier::add_participant(FlowEpochParticipant* participant) {
  if (participant == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  participants_.push_back(participant);
}

void FlowEpochBarrier::set_source_positioner(SourcePositioner positioner) {
  std::lock_guard<std::mutex> lock(mutex_);
  positioner_ = std::move(positioner);
}

core::Status FlowEpochBarrier::run(std::uint64_t epoch, std::chrono::nanoseconds target) {
  std::vector<FlowEpochParticipant*> participants;
  SourcePositioner positioner;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
      // 重复事件不得让新代次提前恢复：直接拒绝，不触碰任何阶段。
      ++stats_.rejections;
      return core::ErrorCode::not_ready;
    }
    running_ = true;
    participants = participants_;
    positioner = positioner_;
  }

  const auto finish = [&](core::Status status) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
      ++stats_.runs;
      if (!status.ok()) {
        ++stats_.failures;
      }
    }
    return status;
  };

  // 阶段 1：全图停发旧代次请求。
  for (FlowEpochParticipant* participant : participants) {
    participant->quiesce(epoch, target);
  }

  // 阶段 2：Source 物理定位（打断在途阻塞读后每个 Source 一次 seek）。
  if (!positioner) {
    return finish(core::ErrorCode::invalid_argument);
  }
  if (const core::Status positioned = positioner(epoch, target); !positioned.ok()) {
    return finish(positioned);
  }

  // 阶段 3：消费者本地重置，不得再次操作 reader。
  for (FlowEpochParticipant* participant : participants) {
    if (const core::Status reset = participant->reset_local(epoch, target); !reset.ok()) {
      return finish(reset);
    }
  }

  // 阶段 4：新代次开始发放。
  for (FlowEpochParticipant* participant : participants) {
    participant->resume(epoch);
  }
  return finish(core::Status{});
}

bool FlowEpochBarrier::running() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return running_;
}

FlowEpochBarrierStats FlowEpochBarrier::stats() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

}  // namespace mediaflow::editor
