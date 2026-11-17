#include "mediaflow/core/runtime/flow_builder.hpp"

namespace mediaflow::core {

FlowError FlowBuilder::connect(Stage& upstream, Stage& downstream) {
  return flow_.connect(upstream, downstream);
}

FlowError FlowBuilder::set_output(Stage& output) noexcept {
  return flow_.set_output(output);
}

FlowBuildResult FlowBuilder::build() noexcept {
  const FlowError error = flow_.validate();
  return FlowBuildResult{std::move(flow_), error};
}

}  // namespace mediaflow::core
