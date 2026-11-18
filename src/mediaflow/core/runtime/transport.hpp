#pragma once

// 播放传输状态（playback-sync D6/D10）。所有可变状态归属 control strand；
// epoch 由 EpochSource 统一发布，seek、变速与停止共用硬取消路径。

#include <chrono>
#include <cstdint>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"

namespace mediaflow::core {

class SerialExecutor;
class TokenAdmission;

enum class TransportState : std::uint8_t {
  stopped,
  playing,
  paused,
};

struct TransportSnapshot {
  std::chrono::nanoseconds playhead{0};
  double speed = 1.0;
  std::uint64_t epoch = 0;
  TransportState state = TransportState::stopped;
};

class Transport {
 public:
  explicit Transport(SerialExecutor& executor) noexcept;

  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;

  // play/pause 只改变运行状态，不推进 epoch；pause 已发放的 token 允许完成。
  Task<TransportSnapshot> play();
  Task<TransportSnapshot> pause();

  // stop 保留播放头，但使旧代次在途工作失效；重复 stop 是空操作。
  Task<TransportSnapshot> stop(TokenAdmission& admission);

  // seek 保持原运行状态；即使落点不变也刷新代次，避免复用旧定位状态。
  Task<Expected<TransportSnapshot>> seek(std::chrono::nanoseconds position,
                                         TokenAdmission& admission);

  // 速率变化是参数突变：更新速率、清空亚纳秒余数并刷新代次。
  Task<Expected<TransportSnapshot>> set_speed(double speed, TokenAdmission& admission);

  // driver 按实际输出节拍推进；暂停和停止时不改变播放头。
  Task<TransportSnapshot> advance(std::chrono::nanoseconds elapsed);
  Task<TransportSnapshot> snapshot() const;

  // 原子快照可供 token 取消路径跨线程读取，不经过 control strand。
  std::uint64_t epoch() const noexcept { return epochs_.current(); }
  CancelView cancel_view() const noexcept { return epochs_.view(); }

 private:
  TransportSnapshot snapshot_unlocked() const noexcept;

  SerialExecutor& executor_;
  EpochSource epochs_;
  TransportState state_ = TransportState::stopped;
  std::chrono::nanoseconds playhead_{0};
  double speed_ = 1.0;
  long double subnanoseconds_ = 0;
};

}  // namespace mediaflow::core
