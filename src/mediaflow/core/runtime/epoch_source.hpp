// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 代次（epoch）权威状态与双层取消（design D10）。
//
// 播放期的权威 epoch 由 Transport 持有（属 playback-sync change）。本层提供
// 运行时可直接使用的最小实现：
//
//   - current：最新目标代次，每次 seek / scrub 事件推进；
//   - floor：硬取消下限，epoch < floor 的在途 token 必须停止且不得输出。
//
// 普通 seek = advance + cancel_before(new)，旧帧立即作废；
// scrub = advance（soft），旧帧变 stale 但继续执行、允许上屏；
// settle = cancel_before(current)，取消中间过程帧，保留最终落点帧；
// cancel_before 同时用于容量压力下驱逐最旧代次。
//
// 在途 token 通过 token.cancelled() / token.stale() 在检查点判断状态；
// 槽位由 TokenAdmission::Slot 以 RAII 归还，取消路径与正常路径共用。
//
// 取消不是终态：seek/停止/重启都只是推进代次；旧 token 因快照落后而作废，
// 新代次 token 立即有效。

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "mediaflow/core/runtime/cancel_view.hpp"
#include "mediaflow/core/runtime/request.hpp"

namespace mediaflow::core {

class TokenAdmission;

class EpochSource {
 public:
  explicit EpochSource(std::uint64_t epoch = 0) noexcept;

  EpochSource(const EpochSource&) = delete;
  EpochSource& operator=(const EpochSource&) = delete;

  std::uint64_t current() const noexcept;
  std::uint64_t floor() const noexcept;

  // 软推进：只更新 current，不取消在途 token。scrub 的每次落点更新使用它。
  std::uint64_t advance() noexcept;

  // 硬 seek：推进 current 并把 floor 追到新代次，批量失效旧槽位。
  // 返回前容量已归还，后续 token 可立即取得槽位。
  std::uint64_t seek(TokenAdmission& admission) noexcept;

  // settle：不推进代次，只把 floor 追到 current 并失效更旧槽位。
  // 已经以 current 代次发出的最终落点 token 不受影响。
  std::size_t settle(TokenAdmission& admission) noexcept;

  // 抬高硬取消下限到 epoch（单调），并失效更旧槽位的租约。
  // 用于 settle、停止会话与容量压力下驱逐最旧代次。返回失效的槽位数。
  std::size_t cancel_before(std::uint64_t epoch, TokenAdmission& admission) noexcept;

  // token 的代次是否已落后于当前目标（软过期）。
  bool stale(const TokenContext& context) const noexcept;
  bool stale(std::uint64_t epoch) const noexcept;

  // 请求是否已被硬取消。
  bool cancelled(const TokenContext& context) const noexcept;
  bool cancelled(std::uint64_t epoch) const noexcept;

  // 交给 TokenPump / TokenContext 的取消视图；生命周期与 *this 相同。
  CancelView view() const noexcept;

 private:
  std::atomic<std::uint64_t> epoch_;
  std::atomic<std::uint64_t> floor_;
};

}  // namespace mediaflow::core
