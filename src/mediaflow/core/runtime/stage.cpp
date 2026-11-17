#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

Stage::Stage(std::string_view name, Executor& executor) : name_(name), executor_(executor) {}

Task<StageResult> Stage::execute(const Token& token) {
  co_await schedule_on(executor_);
  StageResult result = co_await await_on(executor_, on_execute(token));
  co_return result;
}

Task<StageResult> Stage::execute_input(std::size_t index, const Token& token) {
  StageResult result = co_await await_on(executor_, inputs_[index]->execute(token));
  co_return result;
}

}  // namespace mediaflow::core
