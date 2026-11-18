#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/layer_sample.hpp"
#include "mediaflow/core/runtime/token.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

enum class StageStatus {
  ok,
  // 此刻没有帧，但之后可能出现（解码尚未追上目标、素材开头缺口）。
  missing,
  // 编辑语义上本拍没有素材：该轨道无片段，或片段已播完（source_out 边界）。
  // 与 missing 区分：missing 后续可能补帧，no_material 不会。
  no_material,
  failed,
  // 单条轨道/素材已到流尾：此后该轨道无帧，下游按透明处理；token 照常发放，
  // 不影响其它仍有帧的轨道。
  end_of_stream,
  // 整条流（全部活动轨道）已到流尾：反馈给上层播放控制，由它停止发放 token。
  end_of_file,
  // 汇点因截止时间跳过呈现或写出；token 正常完成并归还槽位。
  skipped,
  // token 所属代次已作废（seek / 会话停止）；不输出、不占位、不算失败。
  // 取消必须是「返回值」：任何阶段都不得销毁协程帧，否则 when_all 永久悬挂。
  cancelled,
};

// 最小错误 stub；完整错误码与 expected 结果类型由后续基础设施任务统一提供。
enum class StageError {
  none,
  invalid_flow,
  too_many_samples,
  // 阶段自身处理失败（解码、转换等），与「无素材」的 missing 区分。
  execution_failed,
};

struct StageResult {
  StageStatus status = StageStatus::missing;
  FrameRef frame;
  // 轨道结果：每 token 最多 kMaxLayerSamples 个图层样本；单帧阶段忽略此字段。
  std::vector<LayerSample> samples;
  StageError error = StageError::none;

  static StageResult success(FrameRef frame) {
    return StageResult{StageStatus::ok, std::move(frame), {}, StageError::none};
  }

  // 轨道链输出。样本数超出上限属于契约破坏，显式失败而非静默截断。
  static StageResult success(std::vector<LayerSample> samples) {
    if (samples.size() > kMaxLayerSamples) {
      return failed(StageError::too_many_samples);
    }
    StageResult result;
    result.status = StageStatus::ok;
    result.samples = std::move(samples);
    return result;
  }

  static StageResult missing() { return {}; }

  static StageResult no_material() {
    return StageResult{StageStatus::no_material, {}, {}, StageError::none};
  }

  static StageResult end_of_stream() {
    return StageResult{StageStatus::end_of_stream, {}, {}, StageError::none};
  }

  static StageResult end_of_file() {
    return StageResult{StageStatus::end_of_file, {}, {}, StageError::none};
  }

  static StageResult skipped() {
    return StageResult{StageStatus::skipped, {}, {}, StageError::none};
  }

  static StageResult cancelled() {
    return StageResult{StageStatus::cancelled, {}, {}, StageError::none};
  }

  static StageResult failed(StageError error) {
    return StageResult{StageStatus::failed, {}, {}, error};
  }
};

class Flow;

// 持久运行时阶段。控制流向下游，数据通过协程返回值向上游回溯。
// 阶段对象跨 token 复用；execute() 不转移阶段或帧的所有权。
//
// 取消：框架在入口、调度后与子任务返回后检查 token.cancelled()，命中即返回
// StageStatus::cancelled，不启动未开始的上游。派生类只在长耗时点补检查点，
// 并且始终以返回值结束协程（不得销毁/遗弃协程帧）。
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

  // 挂接采集端；nullptr 关闭。未挂接时计时器不读时钟、不分配内存。
  void set_metrics(const Metrics* metrics) noexcept { metrics_ = metrics; }
  const Metrics* metrics() const noexcept { return metrics_; }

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
  const Metrics* metrics_ = nullptr;
};

}  // namespace mediaflow::core
