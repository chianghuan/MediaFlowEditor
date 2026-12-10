// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// SourceGate：共享 Source 的串行事务门控（design D4）。
//
// 同一个 SourceId 只有一个物理读取器，多个消费者（轨道链）各自持有逻辑游标。
// 每次 read/seek/flush 都在一把锁内完成「校验代次 → 对齐物理游标 → 读取」，
// 因此并发调用被串行化，旧代次调用既不会读取也不会移动物理游标。
//
// 消费者切换时按该消费者最近交付位置重新定位并跳过已交付包，结果与独立
// 读取器一致；代价是切换时退化吞吐（允许，但不能串流或伪造游标）。

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>

#include "mediaflow/core/error.hpp"
#include "mediaflow/pipeline/packet_source.hpp"

namespace mediaflow::editor {

class SourceReader;

struct SourceGateStats {
  std::uint64_t reads = 0;
  std::uint64_t seeks = 0;
  std::uint64_t flushes = 0;
  std::uint64_t cursor_switches = 0;
  std::uint64_t stale_rejections = 0;
  std::uint64_t skipped_packets = 0;
  // barrier 定位次数（每次对应一次物理 seek）。
  std::uint64_t repositions = 0;
};

class SourceGate {
 public:
  explicit SourceGate(SourceReader& reader);

  SourceGate(const SourceGate&) = delete;
  SourceGate& operator=(const SourceGate&) = delete;

  // 发布新的播放代次；更旧代次的事务一律拒绝，且不触碰物理游标。
  void advance_epoch(std::uint64_t epoch) noexcept;

  // 当前门控代次；新加入的消费者用它作为首个事务代次。
  std::uint64_t current_epoch() const noexcept;

  // 取该消费者的下一个包；类别由其所属链固定。
  core::Expected<pipeline::SourcePacket> read(const pipeline::SourceReadContext& consumer,
                                              ffmpeg::StreamKind kind);

  // 物理定位到不晚于 target 的关键帧，并把该消费者设为当前租约持有者。
  core::Status seek(const pipeline::SourceReadContext& consumer,
                    std::chrono::nanoseconds target);

  // 打断在途阻塞读（design D4）：不取事务锁，供 barrier 在定位前调用。
  // 被打断的 read 以 cancelled 收束；随后的 seek/flush 会复位该标志。
  void abort_in_flight() noexcept;

  // 丢弃读取器内未消费的包；该消费者重新从当前位置开始。
  core::Status flush(const pipeline::SourceReadContext& consumer);

  // barrier 专用（design D5）：打断在途读后对物理读取器定位一次，
  // 并把所有消费者游标对齐到 target、发布新代次。之后各消费者读到的
  // 第一包都从 target 对应的关键帧开始，不需要各自再操作 reader。
  core::Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target);

  const SourceGateStats& stats() const noexcept;

 private:
  struct Cursor {
    // 最近一次 seek 的目标；没有交付过包时用它对齐物理游标。
    std::optional<std::chrono::nanoseconds> position;
    // 最近交付包的 pts；换租约时据此重放并跳过已交付部分。
    std::optional<std::chrono::nanoseconds> last_pts;
  };

  bool stale(const pipeline::SourceReadContext& consumer) const noexcept;

  SourceReader& reader_;
  mutable std::mutex mutex_;
  std::uint64_t epoch_ = 0;
  std::optional<std::uint64_t> lease_;
  std::map<std::uint64_t, Cursor> cursors_;
  SourceGateStats stats_;
};

}  // namespace mediaflow::editor
