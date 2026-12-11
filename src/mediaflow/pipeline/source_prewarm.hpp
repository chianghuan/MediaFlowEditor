// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 来源切换与有界预热（design: 来源切换与有界预热）。
//
// - 预热只到 L0（打开容器/建索引）与 L1（configure 解码器）；L2 必须由 token 驱动。
//   IPrewarmSession 故意不暴露解帧接口，从结构上保证「无 token 不解帧」。
// - L1 占用一个可撤销的会话；预算不足时先撤销更远边界的预热，仍不足则降级 L0。
// - 只预热 lookahead 窗口内的边界，按边界时间有序排队。
// - 转场会话由调用方通过 DecodeSessionBudget 以最高优先级获取，本控制器不持有。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/pipeline/session_budget.hpp"

namespace mediaflow::pipeline {

enum class PrewarmLevel : std::uint8_t {
  none = 0,
  container = 1,  // L0：打开容器并建索引，不占硬件会话
  decoder = 2,    // L1：configure 解码器，占一个可撤销会话
};

// 预热会话：只允许 L0/L1。解帧（L2）不属于预热路径。
class IPrewarmSession {
 public:
  virtual ~IPrewarmSession() = default;

  virtual core::Status open_container() = 0;
  virtual core::Status configure_decoder() = 0;
  // 撤销预热：关闭容器、释放解码器会话。
  virtual void close() noexcept = 0;
};

struct PrewarmRequest {
  // 片段边界时间。
  std::chrono::nanoseconds boundary{0};
  // 当前播放位置，用于 lookahead 窗口判断。
  std::chrono::nanoseconds now{0};
  PrewarmLevel level = PrewarmLevel::decoder;
  // 播放/拖动方向：>= 0 表示正向（预热 boundary >= now），< 0 表示反向（预热 boundary <= now）。
  int direction = 1;
};

struct PrewarmOutcome {
  PrewarmLevel achieved = PrewarmLevel::none;
  // 为给本次预热腾出会话，撤销了更远边界的预热。
  bool revoked_other = false;
  // 请求 L1 但预算不足或 configure 失败，仅达成 L0。
  bool degraded = false;
};

class SourcePrewarmController {
 public:
  using SessionFactory = std::function<std::unique_ptr<IPrewarmSession>()>;

  SourcePrewarmController(DecodeSessionBudget& budget, SessionFactory factory,
                          std::chrono::nanoseconds lookahead_window);
  ~SourcePrewarmController();

  SourcePrewarmController(const SourcePrewarmController&) = delete;
  SourcePrewarmController& operator=(const SourcePrewarmController&) = delete;

  // 提议预热一个边界。窗口外、已过边界或无法达成 L0 时不做任何事。
  PrewarmOutcome prewarm(const PrewarmRequest& request);

  // 撤销指定边界 / 全部预热；撤销后会话立即关闭。
  void cancel(std::chrono::nanoseconds boundary) noexcept;
  void cancel_all() noexcept;

  PrewarmLevel level_at(std::chrono::nanoseconds boundary);
  std::size_t count();

  // 为一条处于交叠转场的轨道预留两路会话（最高优先级，默认允许超发以确保转场必达）。
  // 当 allow_overshoot=false 且不足两路时全部归还并返回空。
  std::vector<DecodeSessionBudget::Lease> reserve_transition_pair(bool allow_overshoot = true);

 private:
  struct Entry {
    Entry() = default;
    Entry(PrewarmLevel level_value, std::unique_ptr<IPrewarmSession> session_value,
          DecodeSessionBudget::Lease lease_value);
    Entry(Entry&&) noexcept = default;
    Entry& operator=(Entry&&) noexcept = default;
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;
    ~Entry();

    PrewarmLevel level = PrewarmLevel::none;
    std::unique_ptr<IPrewarmSession> session;
    DecodeSessionBudget::Lease lease;
  };

  // 撤销所有沿当前运动方向比 boundary 更远的预热；返回是否发生过撤销。
  bool revoke_farther(std::chrono::nanoseconds boundary, int direction);

  // 预算侧撤销预热后，租约失效但控制器尚不知情；查询/再预热前回收这些条目。
  void prune_revoked();

  DecodeSessionBudget& budget_;
  SessionFactory factory_;
  std::chrono::nanoseconds lookahead_window_;
  std::map<std::chrono::nanoseconds, Entry> entries_;
};

}  // namespace mediaflow::pipeline
