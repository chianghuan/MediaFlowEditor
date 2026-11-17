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

  // 把采集端挂到全部阶段；nullptr 关闭。重编译后新增的阶段需重新挂接。
  void set_metrics(const Metrics* metrics) noexcept;

  // 增量更新用：断开该阶段作为上游的全部连接并释放其所有权；若是输出则清空输出。
  void remove_stage(Stage& stage);

  // 增量更新用：重设下游阶段的上游集合，顺序即后续拉取/汇合顺序。
  // 重新连接既有阶段实例，不重建阶段。
  FlowError set_inputs(Stage& downstream, const std::vector<Stage*>& upstreams);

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
