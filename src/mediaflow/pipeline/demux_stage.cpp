#include "mediaflow/pipeline/demux_stage.hpp"

#include <utility>

namespace mediaflow::pipeline {

DemuxStage::DemuxStage(IEncodedPacketSource& source, core::Executor& io_executor,
                       core::Executor& consumer_executor, Config config)
    : prefetch_(source, io_executor, consumer_executor,
                PacketPrefetcher::Config{config.kind, config.prefetch_capacity}),
      config_(config) {}

core::Task<core::Status> DemuxStage::fill() {
  const std::size_t depth = config_.lookahead == 0 ? 1 : config_.lookahead;
  while (lookahead_.size() < depth && !source_eof_) {
    core::Expected<SourcePacket> packet = co_await prefetch_.next();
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

core::Task<core::Expected<SourcePacket>> DemuxStage::next() {
  for (;;) {
    if (lookahead_.empty()) {
      if (exhausted_ || source_eof_) {
        exhausted_ = true;
        co_return core::ErrorCode::container_eof;
      }
      const core::Status filled = co_await fill();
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

core::Task<core::Status> DemuxStage::seek(std::chrono::nanoseconds timeline_ts) {
  reset();
  const core::Status status = co_await prefetch_.seek(timeline_ts);
  if (!status.ok()) {
    co_return status;
  }
  ++segment_;
  co_return core::Status{};
}

void DemuxStage::reset() noexcept {
  lookahead_.clear();
  exhausted_ = false;
  source_eof_ = false;
  out_of_range_tail_ = 0;
}

}  // namespace mediaflow::pipeline
