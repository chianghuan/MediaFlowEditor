#include "mediaflow/pipeline/video_decode_stage.hpp"

#include <optional>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::ErrorCode;
using core::StageError;
using core::StageResult;

}  // namespace

VideoDecodeStage::VideoDecodeStage(std::string_view name, core::Executor& executor,
                                   std::unique_ptr<hal::IVideoDecoder> decoder,
                                   DemuxStage& demux, VideoDecodeConfig config)
    : Stage(name, executor),
      decoder_(std::move(decoder)),
      demux_(demux),
      config_(config) {}

core::Task<StageResult> VideoDecodeStage::on_execute(const core::Token& token) {
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  const std::chrono::nanoseconds target = token.timeline_ts;

  // 代次切换（seek）：flush 是唯一的状态重置入口，并让 demux 重新定位建段。
  if (!have_epoch_ || token.epoch != epoch_) {
    if (have_epoch_) {
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
    }
    reorder_.clear();
    demux_exhausted_ = false;
    // demux 取包/定位可能在 IO 执行器上推进；用 await_on 保证恢复后仍在解码 strand。
    const core::Status sought = co_await core::await_on(executor(), demux_.seek(target));
    if (!sought.ok()) {
      co_return StageResult::failed(StageError::execution_failed);
    }
    epoch_ = token.epoch;
    have_epoch_ = true;
  }

  if (!configured_) {
    const core::Status configured = decoder_->configure(config_.decoder);
    if (!configured.ok()) {
      co_return StageResult::failed(StageError::execution_failed);
    }
    configured_ = true;
  }

  std::size_t packets = 0;
  for (;;) {
    if (token.cancelled()) {
      co_return StageResult::cancelled();
    }

    if (std::optional<hal::DecodedFrame> frame = reorder_.take_for(target)) {
      co_return StageResult::success(std::move(frame->frame));
    }

    if (demux_exhausted_) {
      // 流已结束且没有不晚于目标的帧：该时刻无素材，不是失败。
      co_return StageResult::missing();
    }

    if (packets >= config_.max_packets_per_token) {
      // 坏流保护：避免单个 token 无限推进；按缺失处理，交给失败隔离。
      co_return StageResult::missing();
    }
    ++packets;

    // 取包是异步的：容器 IO 在独立执行器上预读，解码线程不因等 IO 而阻塞。
    core::Expected<SourcePacket> packet =
        co_await core::await_on(executor(), demux_.next());
    if (!packet) {
      if (packet.error() == ErrorCode::container_eof) {
        demux_exhausted_ = true;
        reorder_.mark_end();
        continue;
      }
      co_return StageResult::failed(StageError::execution_failed);
    }

    if (token.cancelled()) {
      co_return StageResult::cancelled();
    }

    if (packet.value().discontinuity) {
      // 不连续：旧参考帧不可再用，flush + 清空重排缓冲后从新段继续。
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
      reorder_.clear();
    }

    if (!decoder_->submit_packet(packet.value().packet).ok()) {
      co_return StageResult::failed(StageError::execution_failed);
    }

    // 把解码器当前可产出的帧全部取出；not_ready 表示需要更多包。
    for (;;) {
      core::Expected<hal::DecodedFrame> decoded = co_await decoder_->retrieve(token);
      if (!decoded) {
        const ErrorCode error = decoded.error();
        if (error == ErrorCode::not_ready || error == ErrorCode::invalid_argument) {
          break;
        }
        if (error == ErrorCode::cancelled) {
          co_return StageResult::cancelled();
        }
        co_return StageResult::failed(StageError::execution_failed);
      }
      reorder_.push(std::move(decoded.value()));
      if (token.cancelled()) {
        co_return StageResult::cancelled();
      }
    }
  }
}

}  // namespace mediaflow::pipeline
