// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 取消视图：token 携带的、跨线程只读的双层代次判据（design D10）。
//
// 两个阈值：
//   - current（最新目标代次）：epoch < current 表示「软过期」（stale）。该帧不是
//     用户当前落点，但可能已经解出，scrub 过程允许它继续执行并上屏。
//   - floor（硬取消下限）：epoch < floor 表示「硬取消」（cancelled）。阶段必须
//     停止工作、不再输出；用于 settle、停止会话与容量驱逐。
//
// 只保存两个指向会话级原子量的指针，按值拷贝零分配；不持锁、不注册等待者、
// 没有回调，检查点可在任意线程调用。代次单调递增，旧 token 不会复活。
// CancelView 的生命周期由 EpochSource 保证，必须长于所有 token 与 Flow。
//
// 节点在检查点轮询 cancelled()；scrub 相关阶段可额外读取 stale() 决定
// 「停止向旧目标解码，但返回已解出的帧」。挂起式取消只用于 driver 的长等待
// （见 coroutine/cancellation.hpp）。

#include <atomic>
#include <cstdint>

namespace mediaflow::core {

class CancelView {
 public:
  CancelView() noexcept = default;

  CancelView(const std::atomic<std::uint64_t>* current,
             const std::atomic<std::uint64_t>* floor) noexcept
      : current_(current), floor_(floor) {}

  bool active() const noexcept { return current_ != nullptr && floor_ != nullptr; }

  // 软过期：不是最新目标，但仍允许跑完、允许上屏。
  bool stale(std::uint64_t token_epoch) const noexcept {
    return current_ != nullptr && token_epoch < current_->load(std::memory_order_acquire);
  }

  // 硬取消：必须停止工作且不得输出。
  bool cancelled(std::uint64_t token_epoch) const noexcept {
    return floor_ != nullptr && token_epoch < floor_->load(std::memory_order_acquire);
  }

  // 最新目标代次；无取消源时返回 0。
  std::uint64_t current() const noexcept {
    return current_ != nullptr ? current_->load(std::memory_order_acquire) : 0;
  }

  std::uint64_t floor() const noexcept {
    return floor_ != nullptr ? floor_->load(std::memory_order_acquire) : 0;
  }

 private:
  const std::atomic<std::uint64_t>* current_ = nullptr;
  const std::atomic<std::uint64_t>* floor_ = nullptr;
};

}  // namespace mediaflow::core
