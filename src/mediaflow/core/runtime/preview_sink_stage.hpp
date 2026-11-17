#pragma once

// 播放输出阶段（design D5/D13）。
//
// 上游合成完成后同步呈现。token 超过截止时间时跳过呈现并正常完成，让槽位
// 及时归还、播放时钟继续推进；丢帧只发生在汇点（D14：节点层不丢帧）。
// deadline 为默认构造值时表示无截止时间，供离线或测试驱动直接使用。

#include <chrono>
#include <functional>
#include <string_view>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/stage.hpp"

namespace mediaflow::core {

class PreviewSinkStage final : public Stage {
 public:
  // 可注入的单调时钟，仅用于截止时间比较；默认 steady_clock::now。
  using NowFn = std::function<std::chrono::steady_clock::time_point()>;

  PreviewSinkStage(std::string_view name, Executor& executor, IFramePresenter& presenter,
                   NowFn now = {});

  // 最近一次成功呈现的耗时：token 进入汇点 → present() 返回。
  // 同步模块（playback-sync）据此读取 present_latency；时间线本身仍由已发布率推导。
  // skipped / cancelled / 失败不更新该值。
  std::chrono::nanoseconds present_latency() const noexcept { return present_latency_; }
  std::size_t presented() const noexcept { return presented_; }

 protected:
  Task<StageResult> on_execute(const Token& token) override;

 private:
  bool late(const Token& token) const;

  IFramePresenter& presenter_;
  NowFn now_;
  std::chrono::nanoseconds present_latency_{0};
  std::size_t presented_ = 0;
};

}  // namespace mediaflow::core
