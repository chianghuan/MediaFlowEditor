#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/token.hpp"

namespace mediaflow::core {

enum class StageStatus {
  ok,
  missing,
  failed,
};

// 最小错误 stub；完整错误码与 expected 结果类型由后续基础设施任务统一提供。
enum class StageError {
  none,
  invalid_flow,
};

struct StageResult {
  StageStatus status = StageStatus::missing;
  FrameRef frame;
  StageError error = StageError::none;

  static StageResult success(FrameRef frame) {
    return StageResult{StageStatus::ok, std::move(frame), StageError::none};
  }

  static StageResult missing() { return {}; }

  static StageResult failed(StageError error) {
    return StageResult{StageStatus::failed, {}, error};
  }
};

class Flow;

// 持久运行时阶段。控制流向下游，数据通过协程返回值向上游回溯。
// 阶段对象跨 token 复用；execute() 不转移阶段或帧的所有权。
class Stage {
 public:
  Stage(std::string_view name, Executor& executor);
  virtual ~Stage() = default;

  Stage(const Stage&) = delete;
  Stage& operator=(const Stage&) = delete;

  // 非虚入口：先切到阶段所属执行器，再调用派生类实现。
  Task<StageResult> execute(const Token& token);

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }
  const std::vector<Stage*>& inputs() const noexcept { return inputs_; }

 protected:
  // 拉取一个上游结果，并保证后续代码回到本阶段所属执行器。
  // index 必须小于 inputs().size()，由阶段实现保证。
  Task<StageResult> execute_input(std::size_t index, const Token& token);

  // 派生类只实现处理逻辑，不负责入口调度。
  virtual Task<StageResult> on_execute(const Token& token) = 0;

 private:
  friend class Flow;

  void add_input(Stage& input) { inputs_.push_back(&input); }

  std::string name_;
  Executor& executor_;
  std::vector<Stage*> inputs_;
};

}  // namespace mediaflow::core
