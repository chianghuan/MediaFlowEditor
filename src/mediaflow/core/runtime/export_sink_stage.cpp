#include "mediaflow/core/runtime/export_sink_stage.hpp"

#include <utility>

namespace mediaflow::core {

ExportSinkStage::ExportSinkStage(std::string_view name, Executor& executor,
                                 IFrameCommitter& committer, TokenId first_token_id,
                                 std::chrono::nanoseconds last_committed_ts, bool has_committed,
                                 TransparentFrameFactory transparent_frame)
    : Stage(name, executor),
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

Task<StageResult> ExportSinkStage::on_execute(const Token& token) {
  if (inputs().size() != 1) {
    co_return StageResult::failed(StageError::invalid_flow);
  }

  if (aborted_ || token.cancelled()) {
    co_return StageResult::cancelled();
  }

  StageResult upstream = co_await execute_input(0, token);
  if (upstream.status == StageStatus::failed || upstream.status == StageStatus::cancelled ||
      upstream.status == StageStatus::skipped) {
    co_return upstream;
  }
  // CFR 导出：上游无帧（missing / no_material / end_of_stream）时用透明帧占位，
  // 输出帧数与时间线时长严格一致；未配置工厂时保持原样返回。
  FrameRef frame = upstream.frame;
  if (!frame.valid()) {
    if (!transparent_frame_) {
      co_return upstream;
    }
    frame = transparent_frame_();
    if (!frame.valid()) {
      co_return StageResult::missing();
    }
  }

  // 等上游期间被取消：不进入待提交队列。
  if (aborted_ || token.cancelled()) {
    co_return StageResult::cancelled();
  }

  if (!epoch_initialized_) {
    epoch_initialized_ = true;
    epoch_ = token.epoch;
  } else if (token.epoch != epoch_) {
    // 单次导出行内 epoch 必须恒定；不同代次属于另一次运行（或旧运行迟到帧），
    // 直接丢弃，不清空当前 pending、也不重置序号。
    co_return StageResult::cancelled();
  }
  if (token.id < next_id_) {
    co_return StageResult::failed(StageError::invalid_flow);
  }

  const auto inserted = pending_.try_emplace(token.id, PendingFrame{token, frame});
  if (!inserted.second) {
    co_return StageResult::failed(StageError::invalid_flow);
  }

  const Status status = commit_ready();
  if (!status.ok()) {
    co_return StageResult::failed(StageError::execution_failed);
  }

  co_return upstream;
}

Status ExportSinkStage::commit_ready() {
  while (!pending_.empty()) {
    auto front = pending_.begin();
    if (front->first != next_id_) {
      break;
    }

    const Token& token = front->second.token;
    if (has_committed_ && token.timeline_ts <= last_committed_ts_) {
      pending_.erase(front);
      return ErrorCode::invalid_argument;
    }

    PhaseTimer present(metrics());
    const Status status = committer_.commit(token, front->second.frame);
    present.record(WaitPhase::present, name(), token);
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
