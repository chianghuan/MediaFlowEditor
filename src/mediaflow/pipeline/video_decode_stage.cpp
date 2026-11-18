#include "mediaflow/pipeline/video_decode_stage.hpp"

#include <iostream>
#include <optional>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::ErrorCode;
using core::StageError;
using core::StageResult;

// 编辑语义边界：片段已结束（终点不含）。倒放时源时刻从 source_in 向 source_out 递减。
bool outside_clip(const core::ClipRequest& request, std::chrono::nanoseconds source_ts) {
  if (request.reversed) {
    return source_ts > request.source_in || source_ts <= request.source_out;
  }
  return source_ts < request.source_in || source_ts >= request.source_out;
}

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

  // 解码器、重排缓冲与 demux 游标都是按 token 串行推进的；并发 token 只排队，
  // 排在后面的 token 不会阻塞其它 strand 上的渲染/呈现。
  co_await execution_lock_.acquire();
  ExecutionLock::Guard lock_guard(execution_lock_);
  if (token.cancelled()) {
    co_return StageResult::cancelled();
  }

  // 本拍的素材请求由控制面按时间线解析。转场重叠时本层只解 A 片段，
  // B 片段的混合由后续阶段承担。
  std::optional<core::ClipRequest> request;
  if (!token.clips.empty()) {
    request = token.clips.front();
  } else if (token.clip_plan) {
    // 控制面已解析过且本轨没有片段：编辑语义上此刻无素材。
    co_return StageResult::no_material();
  }

  const bool reversed = request.has_value() && request->reversed;
  // 解码目标一律是源时刻；没有时间线视图时退回时间线时刻（离线/测试直接驱动）。
  const std::chrono::nanoseconds source_ts =
      request.has_value() ? request->source_ts : token.timeline_ts;

  if (request.has_value() && outside_clip(*request, source_ts)) {
    co_return StageResult::no_material();
  }
  // 倒放的低位 EOS：素材时间轴零点（origin）以下没有可呈现帧。
  if (reversed && source_ts < std::chrono::nanoseconds::zero()) {
    co_return StageResult::end_of_stream();
  }

  // 时间线时刻按 floor 取整，容器 pts 按最近取整；有理帧率（如 1/60s）下两者
  // 可能差 1ns，恰好落在帧边界前会导致该帧永远选不到。用 1us 的容差吸收
  // 表示误差，远小于任何真实帧间隔（240fps 也有 4ms）。
  constexpr std::chrono::nanoseconds kSelectionTolerance = std::chrono::microseconds(1);
  const FrameReorderBuffer::Direction direction =
      reversed ? FrameReorderBuffer::Direction::reverse : FrameReorderBuffer::Direction::forward;
  // 重复/回访目标必须保留当前帧：倒放、变速 < 1，以及源帧率低于输出帧率时
  // 同一源帧都会被多次请求。取走即删会让重复目标找不到不晚于目标的帧，进而
  // 一路解码到素材末尾（单 token 提交上千个包，同步恢复链会耗尽调用栈）。
  const bool hold = true;

  // 安全点已到、缓冲里却没有不晚于目标的帧时，仍允许再探测的包数上限：
  // 乱序产出（B 帧）可能让目标帧晚于更大的 pts 到来。探测不到即复用当前帧，
  // 避免重复目标退化成「解码到素材末尾」。
  // 倒放下解码器一直往高 pts 推进，safe 到了但帧还在越过 target，
  // 多一个探测窗口更稳地确认 target 真的没帧了。
  const std::size_t kReorderProbeLimit = reversed ? 3 : 2;

  // 代次切换（seek）、换片段/素材/方向都必须重置会话：flush 是唯一的状态重置入口，
  // 并让 demux 重新定位建段。
  const bool clip_changed =
      request.has_value() != request_.has_value() ||
      (request.has_value() && (request->clip_id != request_->clip_id ||
                               request->source != request_->source ||
                               request->reversed != request_->reversed));
  if (!have_epoch_ || token.epoch != epoch_ || clip_changed) {
    if (have_epoch_) {
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
    }
    reorder_.clear();
    demux_exhausted_ = false;
    segment_start_pts_.reset();
    last_decoded_pts_.reset();
    // demux 取包/定位可能在 IO 执行器上推进；用 await_on 保证恢复后仍在解码 strand。
    const core::Status sought = co_await core::await_on(executor(), demux_.seek(source_ts));
    if (!sought.ok()) {
      co_return StageResult::failed(StageError::execution_failed);
    }
    epoch_ = token.epoch;
    have_epoch_ = true;
    request_ = request;
    std::cerr << "[dbg] " << name() << " seek tok=" << token.id << " epoch=" << token.epoch
              << " source_ts=" << source_ts.count() / 1000 << "us clip="
              << (request.has_value() ? static_cast<long long>(request->clip_id) : -1)
              << (reversed ? " reversed" : "") << "\n";
  }

  if (!configured_) {
    const core::Status configured = decoder_->configure(config_.decoder);
    if (!configured.ok()) {
      co_return StageResult::failed(StageError::execution_failed);
    }
    configured_ = true;
  }

  std::size_t packets = 0;
  std::size_t probes = 0;
  bool rolled_back = false;
  std::optional<std::chrono::nanoseconds> first_packet_pts;
  std::optional<std::chrono::nanoseconds> last_packet_pts;
  const bool trace = true;
  for (;;) {
    if (token.cancelled()) {
      co_return StageResult::cancelled();
    }

    // 素材物理耗尽（仅正放）：目标已越过最后解出的呈现时刻，不再有帧。
    // 倒放方向相反，高位只是片段起点，取「不晚于目标的最近一帧」即可。
    if (!reversed && demux_exhausted_ && last_decoded_pts_.has_value() &&
        source_ts > *last_decoded_pts_ + kSelectionTolerance) {
      if (trace) {
        std::cerr << "[dbg] " << name() << " tok=" << token.id << " target="
                  << source_ts.count() / 1000 << "us EOF(after-last) last_dec="
                  << last_decoded_pts_->count() / 1000 << "us pkts=" << packets << "\n";
      }
      co_return StageResult::end_of_stream();
    }

    if (std::optional<hal::DecodedFrame> frame =
            reorder_.take_for(source_ts, kSelectionTolerance, direction, hold,
                              demux_exhausted_ || probes >= kReorderProbeLimit)) {
      if (trace) {
        std::cerr << "[dbg] " << name() << " tok=" << token.id << " epoch=" << token.epoch
                  << " target=" << source_ts.count() / 1000 << "us pts="
                  << frame->pts.count() / 1000 << "us pkts=" << packets
                  << " first_pkt=" << (first_packet_pts ? first_packet_pts->count() / 1000 : -1)
                  << " last_pkt=" << (last_packet_pts ? last_packet_pts->count() / 1000 : -1)
                  << (reversed ? " rev" : "") << "\n";
      }
      co_return StageResult::success(std::move(frame->frame));
    }

    // 倒放的数据获取：已经解到目标之后（post-target），缓冲里却没有可用帧，
    // 说明当前 GOP 的低处已被消费完，需要退回目标前最近的关键帧重新解码。
    // 必须在「目标早于本段起点」判定之前：真实 seek 落在目标前，但假源/GOP
    // 边界处段起点可能高于目标，这里应回退而不是误判素材耗尽。
    if (reversed && !rolled_back && last_decoded_pts_.has_value() &&
        *last_decoded_pts_ > source_ts + kSelectionTolerance) {
      rolled_back = true;
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
      reorder_.clear();
      demux_exhausted_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
      packets = 0;
      probes = 0;
      const core::Status sought = co_await core::await_on(executor(), demux_.seek(source_ts));
      if (!sought.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
      if (trace) {
        std::cerr << "[dbg] " << name() << " tok=" << token.id << " rollback target="
                  << source_ts.count() / 1000 << "us\n";
      }
      continue;
    }

    // 定位/换段后，本段最早呈现时刻仍晚于目标：该 target 不可能有帧。
    // 正放继续读只会把素材整体推进到目标之后（开头缺口）；倒放则已到素材低位。
    if (segment_start_pts_.has_value() &&
        source_ts + kSelectionTolerance < *segment_start_pts_) {
      if (trace) {
        std::cerr << "[dbg] " << name() << " tok=" << token.id
                  << " target=" << source_ts.count() / 1000 << "us "
                  << (reversed ? "EOS(below-segment)" : "MISSING(before-segment)")
                  << " first=" << segment_start_pts_->count() / 1000 << "us pkts=" << packets
                  << "\n";
      }
      co_return reversed ? StageResult::end_of_stream() : StageResult::missing();
    }

    if (demux_exhausted_) {
      // 流已结束且没有不晚于目标的帧：该素材此后无帧。
      if (trace) {
        std::cerr << "[dbg] " << name() << " tok=" << token.id
                  << " target=" << source_ts.count() / 1000 << "us EOF pkts=" << packets
                  << " first_pkt=" << (first_packet_pts ? first_packet_pts->count() / 1000 : -1)
                  << " last_pkt=" << (last_packet_pts ? last_packet_pts->count() / 1000 : -1)
                  << " last_dec=" << (last_decoded_pts_ ? last_decoded_pts_->count() / 1000 : -1)
                  << "\n";
      }
      co_return StageResult::end_of_stream();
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
    if (!first_packet_pts) {
      first_packet_pts = packet.value().packet.pts;
    }
    last_packet_pts = packet.value().packet.pts;

    if (packet.value().discontinuity) {
      // 不连续：旧参考帧不可再用，flush + 清空重排缓冲后从新段继续。
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        co_return StageResult::failed(StageError::execution_failed);
      }
      reorder_.clear();
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
    }

    if (!segment_start_pts_.has_value()) {
      // 本段解码顺序的首包时间：B 帧让 pts 可前可后，但都不会早于关键帧的呈现时刻。
      segment_start_pts_ = packet.value().packet.pts;
    }

    // 倒放优化：已解出的最高 pts 越过 target 且当前包的 pts 也越过 target 时，
    // 该包解出的帧不会被当前 token 消费，跳过以节省解码器算力。
    // 仅在 last_decoded_pts_ 已越过 target 后启用，同 GOP 倒放期间不会误跳参考帧。
    if (reversed && last_decoded_pts_.has_value() &&
        *last_decoded_pts_ > source_ts + kSelectionTolerance &&
        packet.value().packet.pts > source_ts + kSelectionTolerance) {
      continue;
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
      const std::chrono::nanoseconds decoded_pts = decoded.value().pts;
      if (!last_decoded_pts_.has_value() || decoded_pts > *last_decoded_pts_) {
        last_decoded_pts_ = decoded_pts;
      }
      reorder_.push(std::move(decoded.value()));
      if (token.cancelled()) {
        co_return StageResult::cancelled();
      }
    }
    // 本拍又前进了一个包：探测预算用于确认目标帧确实不会再来。
    ++probes;
  }
}

}  // namespace mediaflow::pipeline
