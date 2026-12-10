// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/source_gate.hpp"

#include <utility>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/editor/source_runtime.hpp"

namespace mediaflow::editor {

SourceGate::SourceGate(SourceReader& reader) : reader_(reader) {}

void SourceGate::advance_epoch(std::uint64_t epoch) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  epoch_ = epoch;
  // 代次变化后旧租约失效：下一次读取必须重新对齐到消费者游标。
  lease_.reset();
}

std::uint64_t SourceGate::current_epoch() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return epoch_;
}

bool SourceGate::stale(const pipeline::SourceReadContext& consumer) const noexcept {
  return consumer.epoch < epoch_;
}

core::Expected<pipeline::SourcePacket> SourceGate::read(
    const pipeline::SourceReadContext& consumer, ffmpeg::StreamKind kind) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stale(consumer)) {
    ++stats_.stale_rejections;
    return core::ErrorCode::cancelled;
  }
  ++stats_.reads;

  Cursor& cursor = cursors_[consumer.consumer];
  if (!lease_.has_value() || *lease_ != consumer.consumer) {
    ++stats_.cursor_switches;
    lease_ = consumer.consumer;

    // 回到该消费者的最近交付位置，重放并跳过已交付的包，
    // 这样每个消费者看到的包序列与它独占读取器时一致。
    // 尚未交付过包时以最近 seek 目标对齐，避免接手别的消费者的位置。
    // 跳过以呈现时间为准：重新定位后读取器对 dts 的展开会重新起算，
    // 跨 reposition 比较 dts 会漏判（同一帧的 dts 可能相差纳秒级）。
    const std::optional<std::chrono::nanoseconds> anchor =
        cursor.last_pts.has_value() ? cursor.last_pts : cursor.position;
    if (anchor.has_value()) {
      if (const core::Status sought = reader_.seek(*anchor); !sought.ok()) {
        return sought.error();
      }
    }
    if (cursor.last_pts.has_value()) {
      for (;;) {
        core::Expected<ffmpeg::EncodedPacket> packet =
            core::sync_wait(reader_.next_packet(kind));
        if (!packet) {
          return packet.error();
        }
        ++stats_.skipped_packets;
        if (packet.value().pts == *cursor.last_pts) {
          break;
        }
      }
    }
  }

  core::Expected<ffmpeg::EncodedPacket> packet = core::sync_wait(reader_.next_packet(kind));
  if (!packet) {
    return packet.error();
  }
  cursor.last_pts = packet.value().pts;
  return pipeline::SourcePacket{std::move(packet).value(), false};
}

void SourceGate::abort_in_flight() noexcept { reader_.abort_reads(true); }

core::Status SourceGate::reposition(std::uint64_t epoch, std::chrono::nanoseconds target) {
  std::lock_guard<std::mutex> lock(mutex_);
  // 已持有事务锁：没有在途读，先复位打断标志再定位。
  reader_.abort_reads(false);
  ++stats_.repositions;
  ++stats_.seeks;
  if (const core::Status sought = reader_.seek(target); !sought.ok()) {
    return sought;
  }
  epoch_ = epoch;
  lease_.reset();
  for (auto& [id, cursor] : cursors_) {
    cursor.position = target;
    cursor.last_pts.reset();
  }
  return {};
}

core::Status SourceGate::seek(const pipeline::SourceReadContext& consumer,
                              std::chrono::nanoseconds target) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stale(consumer)) {
    ++stats_.stale_rejections;
    return core::ErrorCode::cancelled;
  }
  ++stats_.seeks;
  // 已持有事务锁：此刻没有在途读，复位打断标志，避免定位本身被打断。
  reader_.abort_reads(false);
  if (const core::Status sought = reader_.seek(target); !sought.ok()) {
    return sought;
  }
  Cursor& cursor = cursors_[consumer.consumer];
  cursor.position = target;
  cursor.last_pts.reset();
  lease_ = consumer.consumer;
  return {};
}

core::Status SourceGate::flush(const pipeline::SourceReadContext& consumer) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stale(consumer)) {
    ++stats_.stale_rejections;
    return core::ErrorCode::cancelled;
  }
  ++stats_.flushes;
  // 已持有事务锁：复位打断标志后再丢弃读取器缓冲。
  reader_.abort_reads(false);
  if (const core::Status flushed = reader_.flush(); !flushed.ok()) {
    return flushed;
  }
  Cursor& cursor = cursors_[consumer.consumer];
  cursor.last_pts.reset();
  lease_ = consumer.consumer;
  return {};
}

const SourceGateStats& SourceGate::stats() const noexcept { return stats_; }

}  // namespace mediaflow::editor
