#include "mediaflow/core/runtime/flow.hpp"

#include <unordered_set>
#include <utility>

namespace mediaflow::core {

namespace {

// 检查 start 是否已经直接或间接拉取 target。
// 若是，再添加 target -> start 的上游关系就会成环。
bool depends_on(const Stage& start, const Stage& target) {
  std::vector<const Stage*> pending{&start};
  std::unordered_set<const Stage*> visited;

  while (!pending.empty()) {
    const Stage* current = pending.back();
    pending.pop_back();
    if (current == &target) {
      return true;
    }
    if (!visited.insert(current).second) {
      continue;
    }
    for (const Stage* input : current->inputs()) {
      pending.push_back(input);
    }
  }
  return false;
}

}  // namespace

Flow::Flow(Flow&& other) noexcept
    : stages_(std::move(other.stages_)), output_(std::exchange(other.output_, nullptr)) {}

Flow& Flow::operator=(Flow&& other) noexcept {
  if (this != &other) {
    stages_ = std::move(other.stages_);
    output_ = std::exchange(other.output_, nullptr);
  }
  return *this;
}

Task<StageResult> Flow::execute(const Token& token) {
  if (output_ == nullptr) {
    co_return StageResult::failed(StageError::invalid_flow);
  }
  co_return co_await output_->execute(token);
}

FlowError Flow::validate() const noexcept {
  if (output_ == nullptr) {
    return FlowError::no_output;
  }
  if (!owns(*output_)) {
    return FlowError::unknown_stage;
  }
  return FlowError::none;
}

void Flow::add_stage(std::unique_ptr<Stage> stage) {
  stages_.push_back(std::move(stage));
}

FlowError Flow::connect(Stage& upstream, Stage& downstream) {
  if (!owns(upstream) || !owns(downstream)) {
    return FlowError::unknown_stage;
  }
  for (const Stage* input : downstream.inputs()) {
    if (input == &upstream) {
      return FlowError::duplicate_input;
    }
  }
  if (depends_on(upstream, downstream)) {
    return FlowError::cycle;
  }

  downstream.add_input(upstream);
  return FlowError::none;
}

FlowError Flow::set_output(Stage& output) noexcept {
  if (!owns(output)) {
    return FlowError::unknown_stage;
  }
  output_ = &output;
  return FlowError::none;
}

bool Flow::owns(const Stage& stage) const noexcept {
  for (const auto& candidate : stages_) {
    if (candidate.get() == &stage) {
      return true;
    }
  }
  return false;
}

}  // namespace mediaflow::core
