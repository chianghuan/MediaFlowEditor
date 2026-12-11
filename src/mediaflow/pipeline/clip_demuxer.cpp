// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/clip_demuxer.hpp"

#include <utility>

namespace mediaflow::pipeline {

ClipDemuxer::ClipDemuxer(IEncodedPacketSource& source, core::Executor& io_executor,
                         core::Executor& consumer_executor, Config config)
    : prefetch_(source, io_executor, consumer_executor,
                PacketPrefetcher::Config{config.kind, config.prefetch_capacity,
                                         SourceReadContext{config.consumer, 0}}),
      config_(config) {}

void ClipDemuxer::set_epoch(std::uint64_t epoch) noexcept {
  // 代次只影响读取事务归属；ClipDemuxer 本身不保存，预读器负责作废旧代次。
  continued_ = false;
  prefetch_.set_epoch(epoch);
}

void ClipDemuxer::reset_after_reposition(std::uint64_t epoch,
                                         std::chrono::nanoseconds source_target) noexcept {
  prefetch_.set_epoch(epoch);
  reset();
  // 上一代次可能在旧位置读到 EOF：清掉耗尽状态并从新落点重新补位。
  prefetch_.restart();
  positioned_epoch_ = epoch;
  positioned_target_ = source_target;
  positioned_ = true;
  continued_ = false;
}

void ClipDemuxer::continue_after_epoch(std::uint64_t epoch,
                                       std::chrono::nanoseconds source_target) noexcept {
  prefetch_.continue_epoch(epoch);
  positioned_epoch_ = epoch;
  positioned_target_ = source_target;
  positioned_ = true;
  continued_epoch_ = epoch;
  continued_ = true;
}

bool ClipDemuxer::can_continue() const noexcept {
  return !exhausted_ && prefetch_.can_continue();
}

bool ClipDemuxer::positioned_for(std::uint64_t epoch,
                                 std::chrono::nanoseconds source_target) const noexcept {
  return positioned_ && positioned_epoch_ == epoch && positioned_target_ == source_target;
}

bool ClipDemuxer::continued_for(std::uint64_t epoch) const noexcept {
  return continued_ && continued_epoch_ == epoch;
}

core::Task<core::Status> ClipDemuxer::fill(core::CancelView cancel, std::uint64_t cancel_epoch) {
  const std::size_t depth = config_.lookahead == 0 ? 1 : config_.lookahead;
  while (lookahead_.size() < depth && !source_eof_) {
    if (cancel.cancelled(cancel_epoch)) {
      co_return core::ErrorCode::cancelled;
    }
    core::Expected<SourcePacket> packet = co_await prefetch_.next(cancel, cancel_epoch);
    if (!packet) {
      if (packet.error() == core::ErrorCode::container_eof) {
        source_eof_ = true;
        break;
      }
      co_return packet.error();
    }
    // 不跨不连续点预读：新段的包由新段读取，避免旧段预读混入新时间轴。
    const bool discontinuity = packet.value().discontinuity;
    lookahead_.push_back(std::move(packet.value()));
    if (discontinuity) {
      break;
    }
  }
  co_return core::Status{};
}

core::Task<core::Expected<SourcePacket>> ClipDemuxer::next(core::CancelView cancel,
                                                           std::uint64_t cancel_epoch) {
  for (;;) {
    if (cancel.cancelled(cancel_epoch)) {
      co_return core::ErrorCode::cancelled;
    }
    if (lookahead_.empty()) {
      if (exhausted_ || source_eof_) {
        exhausted_ = true;
        co_return core::ErrorCode::container_eof;
      }
      const core::Status filled = co_await fill(cancel, cancel_epoch);
      if (!filled.ok()) {
        co_return filled.error();
      }
      if (lookahead_.empty()) {
        exhausted_ = true;
        co_return core::ErrorCode::container_eof;
      }
    }

    SourcePacket packet = std::move(lookahead_.front());
    lookahead_.pop_front();

    if (packet.discontinuity) {
      // 段重建：旧段的预读全部失效，段号递增供解码层判断是否已 flush。
      lookahead_.clear();
      ++segment_;
    }

    if (config_.range.contains(packet.packet.pts)) {
      co_return std::move(packet);
    }

    // 范围尾部：B 帧可能让解码顺序晚于呈现顺序越过上界，继续读有界深度。
    if (config_.range.bounded() && packet.packet.pts >= config_.range.end) {
      const std::size_t tail_depth = config_.lookahead == 0 ? 1 : config_.lookahead;
      ++out_of_range_tail_;
      if (out_of_range_tail_ >= tail_depth) {
        exhausted_ = true;
        co_return core::ErrorCode::container_eof;
      }
    }
  }
}

core::Task<core::Status> ClipDemuxer::seek(std::chrono::nanoseconds timeline_ts) {
  reset();
  // 主动 seek 会移动 reader，此前的 barrier 定位记录随即失效。
  positioned_ = false;
  continued_ = false;
  const core::Status status = co_await prefetch_.seek(timeline_ts);
  if (!status.ok()) {
    co_return status;
  }
  ++segment_;
  co_return core::Status{};
}

void ClipDemuxer::reset() noexcept {
  lookahead_.clear();
  exhausted_ = false;
  source_eof_ = false;
  out_of_range_tail_ = 0;
}

void ClipDemuxer::abort(bool preserve_cache) noexcept { prefetch_.abort(preserve_cache); }

void ClipDemuxer::clear_abort() noexcept { prefetch_.clear_abort(); }

}  // namespace mediaflow::pipeline
