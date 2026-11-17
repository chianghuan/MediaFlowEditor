#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

Stage::Stage(std::string_view name, Executor& executor) : name_(name), executor_(executor) {}

Task<StageResult> Stage::execute(const Token& token) {
  // 启动前取消：连调度都省掉，driver 可直接丢弃 token 并归还槽位。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  co_await schedule_on(executor_);
  // 排队期间可能被 seek 作废。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  PhaseTimer wall(metrics_);
  StageResult result = co_await await_on(executor_, on_execute(token));
  wall.record(WaitPhase::wall, name_, token);
  // 取消优先于已产生的输出：过期帧不得逃逸到汇点。
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }
  co_return result;
}

Task<StageResult> Stage::execute_input(std::size_t index, const Token& token) {
  PhaseTimer upstream(metrics_);
  StageResult result = co_await await_on(executor_, inputs_[index]->execute(token));
  // 归属等待方：该样本表示本阶段为这个上游花掉的挂起时间。
  upstream.record(WaitPhase::upstream, name_, token);
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }
  co_return result;
}

}  // namespace mediaflow::core
