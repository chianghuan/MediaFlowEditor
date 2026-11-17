#include "mediaflow/core/runtime/preview_sink_stage.hpp"

#include <utility>

namespace mediaflow::core {

namespace {

constexpr std::chrono::steady_clock::time_point kNoDeadline{};

}  // namespace

PreviewSinkStage::PreviewSinkStage(std::string_view name, Executor& executor,
                                   IFramePresenter& presenter, NowFn now)
    : Stage(name, executor), presenter_(presenter), now_(std::move(now)) {
  if (!now_) {
    now_ = [] { return std::chrono::steady_clock::now(); };
  }
}

bool PreviewSinkStage::late(const Token& token) const {
  return token.deadline != kNoDeadline && now_() > token.deadline;
}

Task<StageResult> PreviewSinkStage::on_execute(const Token& token) {
  if (inputs().size() != 1) {
    co_return StageResult::failed(StageError::invalid_flow);
  }

  // 已作废的代次：不拉上游、不呈现，token 以取消结果正常收尾。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  const std::chrono::steady_clock::time_point started = now_();

  // 入口已迟到：不拉上游，直接归还槽位。
  if (late(token)) {
    co_return StageResult::skipped();
  }

  StageResult upstream = co_await execute_input(0, token);
  if (upstream.status != StageStatus::ok) {
    co_return upstream;
  }
  if (!upstream.frame.valid()) {
    co_return StageResult::missing();
  }

  // 等上游期间被 seek 作废或超时：都不呈现。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }
  if (late(token)) {
    co_return StageResult::skipped();
  }

  PhaseTimer present(metrics());
  const Status presented = presenter_.present(token, upstream.frame);
  present.record(WaitPhase::present, name(), token);
  if (!presented.ok()) {
    co_return StageResult::failed(StageError::execution_failed);
  }

  present_latency_ = std::chrono::duration_cast<std::chrono::nanoseconds>(now_() - started);
  ++presented_;

  co_return upstream;
}

}  // namespace mediaflow::core
