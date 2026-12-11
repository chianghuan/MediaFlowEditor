// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/export_sink_stage.hpp"

#include <utility>

#include "mediaflow/core/runtime/run_on.hpp"

namespace mediaflow::core {

ExportSinkStage::ExportSinkStage(std::string_view name, Executor& executor,
                                 IFrameCommitter& committer, TokenId first_token_id,
                                 std::chrono::nanoseconds last_committed_ts, bool has_committed,
                                 TransparentFrameFactory transparent_frame)
    : VideoStage(name, executor),
      committer_(committer),
      transparent_frame_(std::move(transparent_frame)),
      next_id_(first_token_id),
      last_committed_ts_(last_committed_ts),
      has_committed_(has_committed) {}

void ExportSinkStage::abort() noexcept {
  aborted_ = true;
  // 只丢弃未提交窗口；序号与时间戳检查点保留，供续导使用。
  pending_.clear();
}

void ExportSinkStage::resume(TokenId next_token_id,
                             std::chrono::nanoseconds last_committed_ts,
                             bool has_committed) noexcept {
  pending_.clear();
  aborted_ = false;
  epoch_initialized_ = false;
  next_id_ = next_token_id;
  last_committed_ts_ = last_committed_ts;
  has_committed_ = has_committed;
  committed_ = 0;
}

Task<VideoResult> ExportSinkStage::on_execute(const VideoToken& token) {
  if (inputs().size() != 1) {
    co_return VideoResult::failed(StageError::invalid_flow);
  }

  if (aborted_ || token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  VideoResult upstream = co_await execute_input(0, token);
  co_return consume_on_executor(token, std::move(upstream));
}

Task<VideoResult> ExportSinkStage::consume(const VideoToken& token, VideoResult upstream) {
  return run_on<VideoResult>(
      executor(), token, name(), metrics(),
      [this, &token, res = std::move(upstream)]() mutable -> Task<VideoResult> {
        if (aborted_ || token.cancelled()) {
          co_return VideoResult::cancelled();
        }
        co_return consume_on_executor(token, std::move(res));
      });
}

VideoResult ExportSinkStage::consume_on_executor(const VideoToken& token, VideoResult upstream) {
  if (upstream.status == StageStatus::failed || upstream.status == StageStatus::cancelled ||
      upstream.status == StageStatus::skipped) {
    return upstream;
  }
  // CFR 导出：上游无帧（missing / no_material / end_of_stream）时用透明帧占位，
  // 输出帧数与时间线时长严格一致；未配置工厂时保持原样返回。
  FrameRef frame = upstream.frame;
  if (!frame.valid()) {
    if (!transparent_frame_) {
      return upstream;
    }
    frame = transparent_frame_();
    if (!frame.valid()) {
      return VideoResult::missing();
    }
  }

  // 等上游期间被取消：不进入待提交队列。
  if (aborted_ || token.cancelled()) {
    return VideoResult::cancelled();
  }

  if (!epoch_initialized_) {
    epoch_initialized_ = true;
    epoch_ = token.context.epoch;
  } else if (token.context.epoch != epoch_) {
    // 单次导出行内 epoch 必须恒定；不同代次属于另一次运行（或旧运行迟到帧），
    // 直接丢弃，不清空当前 pending、也不重置序号。
    return VideoResult::cancelled();
  }
  if (token.context.id < next_id_) {
    return VideoResult::failed(StageError::invalid_flow);
  }

  const auto inserted = pending_.try_emplace(token.context.id, PendingFrame{token, frame});
  if (!inserted.second) {
    return VideoResult::failed(StageError::invalid_flow);
  }

  const Status status = commit_ready();
  if (!status.ok()) {
    return VideoResult::failed(StageError::execution_failed);
  }

  return upstream;
}

Status ExportSinkStage::commit_ready() {
  while (!pending_.empty()) {
    auto front = pending_.begin();
    if (front->first != next_id_) {
      break;
    }

    const VideoToken& token = front->second.token;
    if (has_committed_ && token.timeline_ts <= last_committed_ts_) {
      pending_.erase(front);
      return ErrorCode::invalid_argument;
    }

    PhaseTimer present(metrics());
    const Status status = committer_.commit(token, front->second.frame);
    present.record(WaitPhase::present, name(), token.context);
    if (!status.ok()) {
      pending_.erase(front);
      return status;
    }

    last_committed_ts_ = token.timeline_ts;
    has_committed_ = true;
    ++committed_;
    ++next_id_;
    pending_.erase(front);
  }
  return {};
}

}  // namespace mediaflow::core
