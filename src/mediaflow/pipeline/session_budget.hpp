// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 全局解码会话预算与仲裁（design: 来源切换与有界预热 / runtime-stream-core D3、D18）。
//
// 优先级从高到低：转场 > 常规播放/导出解码 > 预热 > 缩略图批处理。
// - 转场与播放可以在预算不足时撤销预热会话；
// - 预热之间不互相抢占，缩略图只使用剩余预算，不能挤占任何实时会话；
// - watermarks 暴露 active / prewarmed / budget 三项水位。
//
// 会话租约是 RAII 的：析构即归还；被撤销的预热租约不会再重复扣减。

#include <cstddef>
#include <cstdint>
#include <memory>

#include "mediaflow/core/error.hpp"

namespace mediaflow::pipeline {

enum class SessionClass : std::uint8_t {
  overlap_transition = 0,  // 交叠转场（同轨/跨轨双源并发解码，最高优先级）
  playback = 1,            // 常规播放 / 导出解码
  prewarm = 2,             // 可撤销预热
  thumbnail = 3,           // 缩略图批处理（只吃剩余预算）
};

class DecodeSessionBudget {
 private:
  struct State;
  struct Token;

 public:
  // 会话租约：移动语义持有，析构或 release() 归还容量。
  class Lease {
   public:
    Lease() noexcept = default;
    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;
    ~Lease();

    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    bool valid() const noexcept;
    SessionClass session_class() const noexcept;
    void release() noexcept;

   private:
    friend class DecodeSessionBudget;

    Lease(std::shared_ptr<State> state, std::shared_ptr<Token> token) noexcept;

    std::shared_ptr<State> state_;
    std::shared_ptr<Token> token_;
  };

  struct Watermarks {
    std::size_t active = 0;
    std::size_t prewarmed = 0;
    std::size_t budget = 0;
  };

  // capacity 为平台硬限扣除预留后的可用会话数。
  explicit DecodeSessionBudget(std::size_t capacity);
  ~DecodeSessionBudget() = default;

  DecodeSessionBudget(const DecodeSessionBudget&) = delete;
  DecodeSessionBudget& operator=(const DecodeSessionBudget&) = delete;

  std::size_t capacity() const noexcept;
  Watermarks watermarks() const noexcept;

  // 取一个会话租约：
  // - 有空闲：直接成功；
  // - 已满且请求转场/播放：先撤销全部预热后再尝试；
  //   若 allow_overshoot=true 且仍满，则允许必选实时会话（transition/playback）超发并如实记账
  //   （确保 active 真实反映活跃数，阻止预热/缩略图在超载期继续进入）；
  // - 已满且请求预热/缩略图：严格返回 no_slot（绝不超发）。
  core::Expected<Lease> acquire(SessionClass session_class, bool allow_overshoot = false);

  // 将已持有的有效低优先级租约（如 prewarm）原地升级为更高优先级（如 playback/transition），
  // 避免先释放再重建带来的抖动浪费；升级后不再受 revoke_prewarmed() 影响。
  bool promote(Lease& lease, SessionClass target) noexcept;

  // 撤销全部预热会话，返回实际撤销数；已撤销的租约之后析构不会二次归还。
  std::size_t revoke_prewarmed() noexcept;

 private:
  // 调用方必须持有 state.mutex。
  static void revoke_prewarmed_locked(State& state) noexcept;

  std::shared_ptr<State> state_;
};

}  // namespace mediaflow::pipeline
