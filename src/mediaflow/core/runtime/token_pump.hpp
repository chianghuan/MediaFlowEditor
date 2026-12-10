// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// clock-paced token 泵（design D5/D6/D10）。
//
// 职责边界：只做「取槽位 -> 向时钟要时间 -> 发放 token -> 移交槽位」。
// 执行、呈现与写出由下游输出阶段负责；slot 随 token 一并移交，下游以 RAII
// 归还，因此取消、异常与丢弃路径都不会泄漏槽位。
//
// 背压：在途 token 数由 TokenAdmission 的固定容量约束；无空槽时播放态直接丢帧，
// 绝不阻塞时钟。warmup 预卷先填 capacity-1 个在途 token，避免开播瞬间逐帧等待。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"

namespace mediaflow::core {

struct TokenPumpConfig {
  OutputKind output_kind = OutputKind::playback;
  double speed = 1.0;
  std::uint64_t epoch = 0;
  std::vector<TrackId> active_tracks;
  // 控制面素材解析：非空时每拍按时间线解析逐轨 clip，active_tracks 收窄为
  // 有素材的轨道（clip_plan 置位）；为空时沿用上面的静态 active_tracks。
  std::function<std::vector<ClipRequest>(std::chrono::nanoseconds)> clip_resolver;
  // 迟到判定预算；为 0 时取时钟的 frame_interval（D5：超时一帧间隔）。
  // 负数表示不设截止时间（永不迟到）：丢帧/追帧属于音视频同步的职责，
  // 预览等不需要丢弃的场景用负值关闭该判定。
  std::chrono::nanoseconds deadline_budget{0};
  // 会话取消视图；写入每个发放的 token，默认无取消源。
  CancelView cancel;
  // 播放主时钟视图（非拥有）：注入后后半段 Stage 与 PreviewSinkStage 按主时钟节律消费。
  const IMediaClock* media_clock = nullptr;
  // 播放态严重迟到早停阈值；<= 0 表示关闭基于主时钟的过期跳过。
  std::chrono::nanoseconds late_drop_threshold{0};
  // 起泵预卷策略：false 为传统 capacity-1 预卷；true 为填满全部 capacity 槽位（空槽流水线模式）。
  bool warmup_fill_all = false;
};

class TokenPump {
 public:
  // 下游接收 token 及其槽位租约；租约所有权随参数转移，由接收方负责释放。
  using TokenIssuer = std::function<void(VideoToken request, TokenAdmission::Slot slot)>;

  TokenPump(TokenAdmission& admission, const ClockSource& clock, TokenIssuer issuer);

  TokenPump(const TokenPump&) = delete;
  TokenPump& operator=(const TokenPump&) = delete;

  // 启动一次播放会话并执行 warmup 预卷：立即发放 capacity-1 个 token，
  // 不等待其完成。返回实际发放数量；重复调用返回 0。
  std::size_t start(const TokenPumpConfig& config);

  // 以指定起始帧号重定基准并重新起泵：暂停恢复、seek 与循环用。
  // 时间戳按起始帧号换算，因此新会话沿用同一 cadence；统计量累计不重置。
  // 与 start 不同，本入口允许在已启动或已停止的泵上再次调用。
  std::size_t restart(const TokenPumpConfig& config, TokenId start_index);

  // 时钟前进一帧：尝试发放下一个 token。未启动、已停止或准入关闭时返回 false。
  // 无空槽时丢帧：帧序号前进、dropped 增加，但不阻塞调用方。
  bool pump();

  // 更新后续 token 的 epoch；seek 时由控制面在 EpochSource::seek 之后调用。
  // 已在途 token 的失效由准入侧批量完成，pump 不追溯旧 token。
  void set_epoch(std::uint64_t epoch) noexcept { config_.epoch = epoch; }

  // 更新后续 token 的取消视图；seek / 会话切换时由控制面调用。
  void set_cancel(CancelView cancel) noexcept { config_.cancel = cancel; }

  // 跳到指定帧号：越过的帧计入 dropped，用于墙钟反演发现落后时的追帧。
  void skip_to(TokenId index) noexcept;

  // 暂停恢复：不重置 next_index_，沿暂停前已预填位置继续按空槽补发。
  void resume() noexcept;

  // 动态调整后续发放 token 的迟到早停阈值（如周期性置 0 发放保底必画帧）。
  void set_late_drop_threshold(std::chrono::nanoseconds threshold) noexcept {
    config_.late_drop_threshold = threshold;
  }

  void stop() noexcept;
  bool running() const noexcept { return running_; }

  TokenId next_index() const noexcept { return next_index_; }
  std::size_t issued() const noexcept { return issued_; }
  std::size_t dropped() const noexcept { return dropped_; }

 private:
  // 起泵并执行 warmup 预卷；调用方负责设置 config_ 与 next_index_。
  std::size_t begin_session();
  VideoToken make_token() const;
  bool issue_one();

  TokenAdmission& admission_;
  const ClockSource& clock_;
  TokenIssuer issuer_;
  TokenPumpConfig config_;
  TokenId next_index_ = 0;
  std::size_t issued_ = 0;
  std::size_t dropped_ = 0;
  bool started_ = false;
  bool running_ = false;
};

}  // namespace mediaflow::core
