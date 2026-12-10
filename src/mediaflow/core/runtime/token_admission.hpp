// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 槽位/窗口准入控制：在途 token 数量是唯一流控手段（design D5/D10）。
//
// - 播放：固定 K 个槽位，try_acquire 非阻塞，无空槽即丢帧。
// - 导出：窗口深度 D，可用 acquire 阻塞等待空槽，窗口滑动即补发 token。
//
// 槽位以 RAII guard（Slot）持有：guard 析构、显式 release、epoch 批量失效
// 都会归还槽位。异常与取消路径共用同一套归还逻辑，因此不会泄漏。

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/trace.hpp"

namespace mediaflow::core {

class TokenAdmission {
 private:
  struct State;

 public:
  // 槽位租约：只能在 TokenAdmission 上取得，析构或 release() 时归还。
  class Slot {
   public:
    Slot() noexcept = default;
    Slot(Slot&& other) noexcept;
    Slot& operator=(Slot&& other) noexcept;
    ~Slot();

    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

    bool valid() const noexcept { return lease_.has_value(); }

    // 是否已被 epoch 批量失效（容量已归还，token 应停止推进）。
    bool cancelled() const noexcept;

    TokenId token_id() const noexcept { return trace_.token_id; }
    std::uint64_t epoch() const noexcept { return trace_.epoch; }
    TraceContext trace() const noexcept { return trace_; }

    // 主动归还；重复调用安全。
    void release() noexcept;

   private:
    friend class TokenAdmission;

    struct Lease {
      std::shared_ptr<State> state;
      std::size_t index = 0;
      std::uint64_t generation = 0;
    };

    Slot(Lease lease, TraceContext trace) noexcept;

    bool owns_slot() const noexcept;

    std::optional<Lease> lease_;
    TraceContext trace_;
  };

  explicit TokenAdmission(std::size_t capacity);
  ~TokenAdmission();

  TokenAdmission(const TokenAdmission&) = delete;
  TokenAdmission& operator=(const TokenAdmission&) = delete;

  std::size_t capacity() const noexcept;
  std::size_t in_flight() const noexcept;
  std::size_t available() const noexcept;

  // 非阻塞取槽：关闭时返回 shutting_down，无空槽时返回 no_slot。
  Expected<Slot> try_acquire(const VideoToken& token);

  // 阻塞取槽直到有空槽；关闭或超时返回错误。默认无限等待。
  Expected<Slot> acquire(const VideoToken& token,
                         std::chrono::milliseconds timeout = std::chrono::milliseconds::max());

  // 拒绝新 token 并唤醒等待者；已发放的槽位仍由持有者决定何时归还（关停时由排空等待）。
  void close() noexcept;
  bool closed() const noexcept;

  // epoch 变更：批量失效 epoch 小于给定值的在途槽位，立即归还容量。
  // 返回本次失效的槽位数；旧 guard 之后析构不会二次归还。
  std::size_t invalidate_epochs_before(std::uint64_t epoch) noexcept;

  // 等待在途槽位归零（需先 close 才能保证不再新增）。超时返回 false。
  bool wait_for_drain(std::chrono::milliseconds timeout) noexcept;

  std::size_t epoch_invalidated_total() const noexcept;

 private:
  std::shared_ptr<State> state_;
};

}  // namespace mediaflow::core
