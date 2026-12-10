// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 模块生命周期：prepare 资源预热 + 固定顺序关停（design：模块生命周期）。
//
// 关停是单入口：拒绝新任务 -> 排空在途任务并归还槽位 -> 按阶段回收执行器。
// 回收顺序固定为 strand 先于线程池、平台队列最后；中间状态不对外暴露，
// 避免上层绕过顺序造成死锁。

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"

namespace mediaflow::core {

class TokenAdmission;

enum class LifecycleState : std::uint8_t {
  created,
  preparing,
  ready,
  shutting_down,
  stopped,
};

std::string_view lifecycle_state_name(LifecycleState state) noexcept;

// 预热参与者：解码器实例、纹理池、LUT、音频链路等。
class LifecycleParticipant {
 public:
  LifecycleParticipant() = default;
  LifecycleParticipant(const LifecycleParticipant&) = delete;
  LifecycleParticipant& operator=(const LifecycleParticipant&) = delete;

  virtual ~LifecycleParticipant() = default;

  // 必须幂等：重复 prepare 不得重复分配，也不得重置已有状态。
  virtual Status prepare() = 0;

  // 释放预热资源；在排空之后、回收执行器之前调用。
  virtual void shutdown() noexcept = 0;
};

// 执行器回收阶段：strand 先于线程池，平台队列最后。
enum class RecyclePhase : std::uint8_t {
  strands = 0,
  pools = 1,
  platform_queues = 2,
};

class ModuleLifecycle {
 public:
  explicit ModuleLifecycle(TokenAdmission& admission,
                           std::chrono::milliseconds drain_timeout = std::chrono::seconds(5));

  ModuleLifecycle(const ModuleLifecycle&) = delete;
  ModuleLifecycle& operator=(const ModuleLifecycle&) = delete;

  ~ModuleLifecycle() = default;

  // 幂等预热：ready 后重复调用直接返回；preparing 期间的并发调用等待同一结果。
  Status prepare();

  // 单入口关停；可重复调用。排空超时返回 timeout 并保持可重试。
  Status shutdown();

  LifecycleState state() const noexcept;
  bool accepts_work() const noexcept;

  // 必须在 prepare() 之前注册。
  void add_participant(LifecycleParticipant& participant);
  void add_recycle_hook(RecyclePhase phase, std::function<void()> hook);

 private:
  void run_recycle_phase(RecyclePhase phase);

  TokenAdmission& admission_;
  std::chrono::milliseconds drain_timeout_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  LifecycleState state_ = LifecycleState::created;
  bool prepared_ = false;
  ErrorCode prepare_error_ = ErrorCode::none;
  ErrorCode shutdown_error_ = ErrorCode::none;
  std::vector<LifecycleParticipant*> participants_;
  std::array<std::vector<std::function<void()>>, 3> recycle_hooks_;
};

}  // namespace mediaflow::core
