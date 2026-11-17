#pragma once

#include <memory>
#include <type_traits>
#include <utility>

#include "mediaflow/core/runtime/flow.hpp"

namespace mediaflow::core {

// 临时替代未来的 expected<Flow, FlowError>，避免预览框架提前引入结果库。
struct FlowBuildResult {
  Flow flow;
  FlowError error = FlowError::none;

  bool ok() const noexcept { return error == FlowError::none; }
};

// 编辑期/配置期使用的流构建器；不参与每 token 的热路径。
class FlowBuilder {
 public:
  FlowBuilder() = default;

  // 接管既有图，用于增量重建：阶段实例与解码资源随图原样保留。
  explicit FlowBuilder(Flow flow) noexcept : flow_(std::move(flow)) {}

  FlowBuilder(const FlowBuilder&) = delete;
  FlowBuilder& operator=(const FlowBuilder&) = delete;

  // 编辑期访问：用于移除阶段、重设连接与读取已建阶段。
  Flow& flow() noexcept { return flow_; }
  const Flow& flow() const noexcept { return flow_; }

  template <class StageType, class... Args>
  StageType& add_stage(Args&&... args) {
    static_assert(std::is_base_of_v<Stage, StageType>);
    auto stage = std::make_unique<StageType>(std::forward<Args>(args)...);
    StageType& result = *stage;
    flow_.add_stage(std::move(stage));
    return result;
  }

  // connect(upstream, downstream) 表示 downstream 将拉取 upstream。
  // 多输入阶段按 connect 调用顺序保存上游，该顺序即后续有序汇合的依据。
  FlowError connect(Stage& upstream, Stage& downstream);
  FlowError set_output(Stage& output) noexcept;

  // 转移流所有权；Builder 随后可用于构建另一个流。
  FlowBuildResult build() noexcept;

 private:
  Flow flow_;
};

}  // namespace mediaflow::core
