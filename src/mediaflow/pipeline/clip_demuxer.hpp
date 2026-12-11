// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// ClipDemuxer：容器解复用器（时间戳展开与不连续 / B 帧重排 / IO 与解码并行）。
//
// 约束：
// 1. 只消费容器层已展开的 0 起单调纳秒时间，不处理回绕；包按解码顺序输出。
// 2. 输出限制在配置的 [start, end) 时间范围内；范围尾部允许有界预读，
//    避免 B 帧的呈现时间早于前一个解码顺序包而被提前丢弃。
// 3. 不连续事件不得静默吸收：清空预读、段号递增，由解码层据此 flush。
// 4. 预读不跨越不连续点，防止把新段的包混进旧段的预读队列。
// 5. 取包是异步的：容器读固定在独立的 IO 执行器上预读，解码线程不被 IO 阻塞。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/cancel_view.hpp"
#include "mediaflow/pipeline/packet_prefetch.hpp"
#include "mediaflow/pipeline/packet_source.hpp"

namespace mediaflow::pipeline {

struct DemuxRange {
  std::chrono::nanoseconds start{0};
  // 上界（不含）；end <= start 表示不设上界。
  std::chrono::nanoseconds end{0};

  bool bounded() const noexcept { return end > start; }

  bool contains(std::chrono::nanoseconds pts) const noexcept {
    return pts >= start && (!bounded() || pts < end);
  }
};

class ClipDemuxer {
 public:
  struct Config {
    hal::StreamKind kind = hal::StreamKind::video;
    // 读取事务的消费者标识（通常 ClipId 或 TrackId）；同一 Source 上用于隔离逻辑游标。
    std::uint64_t consumer = 0;
    DemuxRange range{};
    // 解复用器内预读包数；0 与 1 等价（至少取到一包才能判断范围）。
    std::size_t lookahead = 4;
    // 异步预读缓存深度（跨 IO/解码线程的内存上界）。
    std::size_t prefetch_capacity = 8;
  };

  // io_executor：容器读取的执行器（必须是串行 strand）；
  // consumer_executor：取包协程的恢复执行器（通常是解码所属 strand）。
  ClipDemuxer(IEncodedPacketSource& source, core::Executor& io_executor,
              core::Executor& consumer_executor, Config config);

  ClipDemuxer(const ClipDemuxer&) = delete;
  ClipDemuxer& operator=(const ClipDemuxer&) = delete;

  // 下一包（解码顺序，已在范围内）；读完或越过范围返回 container_eof。
  // 缓存未命中时挂起协程，IO 在 io_executor 上并行推进；可选透传 CancelView 响应硬取消。
  core::Task<core::Expected<SourcePacket>> next(core::CancelView cancel = {},
                                                std::uint64_t cancel_epoch = 0);

  // 定位：清空预读、重置耗尽状态、调用源 seek，并递增段号。
  core::Task<core::Status> seek(std::chrono::nanoseconds timeline_ts);

  // 更新读取事务的播放代次；变化时作废旧代次的在途预读与缓存。
  void set_epoch(std::uint64_t epoch) noexcept;

  // barrier 已把 Source 定位到 source_target 后调用：只清理本地预读/耗尽状态，
  // 不操作 reader；记录本代次的定位目标供解码器判断是否需要再 seek。
  void reset_after_reposition(std::uint64_t epoch, std::chrono::nanoseconds source_target) noexcept;

  // 同 GOP 前向续解：不清空 lookahead 与预读缓存，仅推进代次并标记本代次允许免 flush 续解。
  void continue_after_epoch(std::uint64_t epoch, std::chrono::nanoseconds source_target) noexcept;

  // 当前解复用器与预读器是否保持流连续，可安全在同 GOP 内前向续解。
  bool can_continue() const noexcept;

  // 本代次是否已由 barrier 定位到该 source_target；是则解码器只需本地重置。
  bool positioned_for(std::uint64_t epoch, std::chrono::nanoseconds source_target) const noexcept;

  // 本代次是否标记为「同 GOP 前向续解」（免 flush、免清空重排缓冲）。
  bool continued_for(std::uint64_t epoch) const noexcept;

  // 清空预读与范围尾部计数，不移动源、不改变段号。
  void reset() noexcept;

  // 主动打断预读器并立即唤醒挂起在 next() 上的消费端协程。可跨线程调用。
  void abort(bool preserve_cache = false) noexcept;

  // 解除打断状态（供新代次恢复时调用）。
  void clear_abort() noexcept;

  bool exhausted() const noexcept { return exhausted_; }
  std::uint64_t segment() const noexcept { return segment_; }
  std::size_t pending_lookahead() const noexcept { return lookahead_.size(); }
  std::size_t in_flight() const noexcept { return prefetch_.in_flight(); }

 private:
  // 预读至 lookahead 深度，遇到不连续点即停，不跨段预读。
  core::Task<core::Status> fill(core::CancelView cancel, std::uint64_t cancel_epoch);

  PacketPrefetcher prefetch_;
  Config config_;

  std::deque<SourcePacket> lookahead_;
  std::uint64_t segment_ = 0;
  bool exhausted_ = false;
  bool source_eof_ = false;
  // 范围尾部连续读到的越界包数：达到预读深度后判定为耗尽。
  std::size_t out_of_range_tail_ = 0;
  // barrier 定位记录：代次 + 素材目标，用于避免重复操作 reader。
  std::uint64_t positioned_epoch_ = 0;
  std::chrono::nanoseconds positioned_target_{0};
  bool positioned_ = false;
  // 同 GOP 前向续解代次记录。
  std::uint64_t continued_epoch_ = 0;
  bool continued_ = false;
};

}  // namespace mediaflow::pipeline
