// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 可观测性采集钩子（design D18）。
//
// 未挂接 MetricsSink 时，PhaseTimer 不读取时钟、不分配内存，热路径只多一次
// 指针判空。样本按 token 与阶段归属；阶段实例被多个在途 token 共享，因此
// 排他耗时不在阶段内累计，而由采集端用 wall - upstream 计算。
//
// 语义：
//   wall      Stage::execute 中 on_execute 的总耗时，包含本阶段等待上游的时间
//   upstream  execute_input 中等待某个上游返回的时间，归属「等待方」阶段
//   排他耗时 = wall - Σ upstream（多输入阶段按 token 求和后相减）

#include <chrono>
#include <cstdint>
#include <string_view>

#include "mediaflow/core/runtime/request.hpp"

namespace mediaflow::core {

enum class WaitPhase {
  admit,     // 等待准入槽位（当前泵采用丢帧背压，暂无等待路径）
  upstream,  // 等待上游阶段返回
  wall,      // 本阶段 on_execute 总耗时，含上游等待
  present,   // 等待上屏或提交
};

struct PhaseSample {
  WaitPhase phase = WaitPhase::wall;
  // 阶段名指向 Stage 内部字符串，生命周期与 Flow 一致；采样端不得长期持有。
  std::string_view stage;
  TokenId token_id = 0;
  std::uint64_t epoch = 0;
  std::chrono::nanoseconds duration{0};
};

class MetricsSink {
 public:
  virtual ~MetricsSink() = default;
  virtual void on_phase(const PhaseSample& sample) = 0;
};

// 采集门面。可注入单调时钟，便于确定性测试。
class Metrics {
 public:
  using Clock = std::chrono::steady_clock;
  using NowFunction = Clock::time_point (*)() noexcept;

  Metrics() noexcept = default;
  explicit Metrics(MetricsSink& sink, NowFunction now = &Clock::now) noexcept;

  bool enabled() const noexcept { return sink_ != nullptr; }

  void phase(WaitPhase phase, std::string_view stage, const TokenContext& context,
             std::chrono::nanoseconds duration) const;

  Clock::time_point now() const noexcept { return now_(); }

 private:
  MetricsSink* sink_ = nullptr;
  NowFunction now_ = &Clock::now;
};

// 只在启用时读取时钟。作为协程局部对象放在调用方栈帧上，跨挂起安全。
class PhaseTimer {
 public:
  explicit PhaseTimer(const Metrics* metrics) noexcept;

  std::chrono::nanoseconds elapsed() const noexcept;

  // 记录到 sinks；未启用时是空操作。
  void record(WaitPhase phase, std::string_view stage, const TokenContext& context) const;

 private:
  const Metrics* metrics_ = nullptr;
  Metrics::Clock::time_point start_{};
};

}  // namespace mediaflow::core
