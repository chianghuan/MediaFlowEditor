#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

enum class FlowError {
  none,
  unknown_stage,
  duplicate_input,
  cycle,
  no_output,
};

class FlowBuilder;

// 拥有整个持久 DAG。阶段地址在 Flow 构建和移动后保持稳定。
class Flow {
 public:
  Flow() = default;
  ~Flow() = default;

  Flow(const Flow&) = delete;
  Flow& operator=(const Flow&) = delete;
  Flow(Flow&& other) noexcept;
  Flow& operator=(Flow&& other) noexcept;

  // 从唯一输出阶段开始拉取整个流；各阶段自行决定如何并行或汇合上游。
  Task<StageResult> execute(const Token& token);

  bool empty() const noexcept { return stages_.empty(); }
  std::size_t stage_count() const noexcept { return stages_.size(); }
  const std::vector<std::unique_ptr<Stage>>& stages() const noexcept { return stages_; }
  Stage* output() const noexcept { return output_; }

  FlowError validate() const noexcept;

 private:
  friend class FlowBuilder;

  void add_stage(std::unique_ptr<Stage> stage);
  FlowError connect(Stage& upstream, Stage& downstream);
  FlowError set_output(Stage& output) noexcept;
  bool owns(const Stage& stage) const noexcept;

  std::vector<std::unique_ptr<Stage>> stages_;
  Stage* output_ = nullptr;
};

}  // namespace mediaflow::core
