// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/pipeline/video_decode_stage.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <utility>

namespace mediaflow::pipeline {

namespace {

using core::ErrorCode;
using core::StageError;
using core::VideoResult;

// 单次 token 内允许连续同步恢复的包数上限。命中预读缓存时 demux/decoder 的
// co_await 都不会真正挂起，Task 的对称转移让父协程在子协程栈帧内继续执行；
// 倒放首个 token、seek 后补帧等长解码会连续提交数百个包，Debug 构建下这些
// 恢复链不再有尾调用优化，C 栈持续累积直至溢出（表现为访问违例与随机符号）。
constexpr std::size_t kMaxInlinePacketsBeforeYield = 32;

// 强制让出执行器：即使已经在本执行器上也真实挂起一次并重新排队。
// schedule_on 在 is_current() 时直接返回（不挂起），无法切断恢复链，因此这里
// 自己实现一个总是挂起的版本。SerialExecutor 会把恢复排到当前 drain 的下一轮，
// 当前协程栈先返回再重新进入，累积的 C 栈帧随之回收。
struct RescheduleAwaiter {
  core::Executor& executor;

  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> handle) { executor.post(handle); }
  void await_resume() const noexcept {}
};

// 编辑语义边界：片段已结束（终点不含）。倒放时源时刻从 source_in 向 source_out 递减。
bool outside_clip(const core::ClipRequest& request, std::chrono::nanoseconds source_ts) {
  if (request.reversed) {
    return source_ts > request.source_in || source_ts <= request.source_out;
  }
  return source_ts < request.source_in || source_ts >= request.source_out;
}

bool trace_scrub_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MEDIAFLOW_TRACE_SCRUB");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

}  // namespace

VideoDecodeStage::VideoDecodeStage(std::string_view name, core::Executor& executor,
                                   std::unique_ptr<hal::IVideoDecoder> decoder,
                                   DemuxStage& demux, VideoDecodeConfig config,
                                   DecodeSessionBudget::Lease session_lease)
    : core::VideoStage(name, executor),
      session_lease_(std::move(session_lease)),
      decoder_(std::move(decoder)),
      demux_(demux),
      config_(config),
      reorder_(config.reorder_budget) {}

DecodeCursorSnapshot VideoDecodeStage::cursor_snapshot() const noexcept {
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  return cursor_snapshot_;
}

void VideoDecodeStage::publish_cursor() noexcept {
  DecodeCursorSnapshot snap;
  snap.active = have_epoch_;
  snap.can_continue_forward = have_epoch_ && !stream_continuity_broken_ && !demux_exhausted_;
  if (request_.has_value()) {
    snap.has_clip = true;
    snap.clip_id = request_->clip_id;
    snap.source = request_->source;
    snap.reversed = request_->reversed;
  }
  snap.exhausted = demux_exhausted_;
  snap.has_evicted = reorder_.evicted_max_pts().has_value();
  snap.earliest_cached_pts = reorder_.earliest_pts();
  snap.last_decoded_pts = last_decoded_pts_;
  std::lock_guard<std::mutex> lock(cursor_mutex_);
  cursor_snapshot_ = snap;
}

core::Task<VideoResult> VideoDecodeStage::on_execute(const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  // 解码器、重排缓冲与 demux 游标都是按 token 串行推进的；并发 token 只排队，
  // 排在后面的 token 不会阻塞其它 strand 上的渲染/呈现。
  co_await execution_lock_.acquire();
  ExecutionLock::Guard lock_guard(execution_lock_);
  struct CursorPublisher {
    VideoDecodeStage* self;
    ~CursorPublisher() { self->publish_cursor(); }
  } cursor_publisher{this};
  if (token.cancelled()) {
    co_return VideoResult::cancelled();
  }

  // 本拍的素材请求由控制面按时间线解析。转场重叠时本层只解 A 片段，
  // B 片段的混合由后续阶段承担。
  std::optional<core::ClipRequest> request;
  if (!token.clips.empty()) {
    request = token.clips.front();
  } else if (token.clip_plan) {
    // 控制面已解析过且本轨没有片段：编辑语义上此刻无素材。
    co_return VideoResult::no_material();
  }

  const bool reversed = request.has_value() && request->reversed;
  // 解码目标一律是源时刻；没有时间线视图时退回时间线时刻（离线/测试直接驱动）。
  const std::chrono::nanoseconds source_ts =
      request.has_value() ? request->source_ts : token.timeline_ts;

  if (request.has_value() && outside_clip(*request, source_ts)) {
    co_return VideoResult::no_material();
  }
  // 倒放的低位 EOS：素材时间轴零点（origin）以下没有可呈现帧。
  if (reversed && source_ts < std::chrono::nanoseconds::zero()) {
    co_return VideoResult::end_of_stream();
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

  // 代次切换（seek）、换片段/素材/方向时检查是否满足同 GOP 前向续解；
  // 若满足则保留热解码器 DPB 与重排缓冲免 flush 向前追帧，否则走完整 flush + 重定位。
  const bool clip_changed =
      request.has_value() != request_.has_value() ||
      (request.has_value() && (request->clip_id != request_->clip_id ||
                               request->source != request_->source ||
                               request->reversed != request_->reversed));
  const bool keyframe_mode =
      token.keyframe_only ||
      (token.scrub.active && token.scrub.accuracy == core::SeekAccuracy::keyframe);
  if (!have_epoch_ || token.context.epoch != epoch_ || clip_changed) {
    const bool can_continue_same_gop =
        have_epoch_ && !clip_changed && !reversed && !demux_exhausted_ &&
        !stream_continuity_broken_ && !keyframe_mode &&
        demux_.continued_for(token.context.epoch);
    if (can_continue_same_gop) {
      reorder_.prune_forward(source_ts + kSelectionTolerance);
      epoch_ = token.context.epoch;
      request_ = request;
    } else {
      if (have_epoch_) {
        const core::Status flushed = decoder_->flush();
        if (!flushed.ok()) {
          stream_continuity_broken_ = true;
          co_return VideoResult::failed(StageError::execution_failed);
        }
        flush_count_.fetch_add(1, std::memory_order_relaxed);
      }
      reorder_.clear();
      demux_exhausted_ = false;
      stream_continuity_broken_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
      gop_seek_armed_ = true;
      // 正放与倒放都从当前目标定位：reader 使用 BACKWARD，倒放会落到目标前的
      // 最近关键帧，随后只解码该 GOP 内到目标的帧。目标继续递减越过关键帧时，
      // 由下方回退分支 seek 到前一 GOP，不再一次性解码整个片段。
      const auto seek_target = source_ts;
      // 先发布本 token 的代次，旧代次的在途预读随之作废（design D4）。
      demux_.set_epoch(token.context.epoch);
      // barrier 已把 Source 物理定位到本次落点时，消费者只做本地重置，
      // 禁止每条链各自再 seek reader（design D5）。
      if (!demux_.positioned_for(token.context.epoch, seek_target)) {
        // demux 取包/定位可能在 IO 执行器上推进；用 await_on 保证恢复后仍在解码 strand。
        const core::Status sought = co_await core::await_on(executor(), demux_.seek(seek_target));
        if (!sought.ok()) {
          if (sought.error() == ErrorCode::cancelled || token.cancelled()) {
            co_return VideoResult::cancelled();
          }
          co_return VideoResult::failed(StageError::execution_failed);
        }
      }
      epoch_ = token.context.epoch;
      have_epoch_ = true;
      request_ = request;
    }
  }

  if (!configured_) {
    const core::Status configured = decoder_->configure(config_.decoder);
    if (!configured.ok()) {
      co_return VideoResult::failed(StageError::execution_failed);
    }
    configured_ = true;
  }

  // 极速关键帧模式：仅提交目标前最近 1 个关键帧包并必要时 drain 出帧即返回，跳过全部 P/B 帧。
  if (keyframe_mode) {
    stream_continuity_broken_ = true;
    for (std::size_t scanned = 0; scanned < config_.max_packets_per_token; ++scanned) {
      if (token.cancelled()) {
        co_return VideoResult::cancelled();
      }
      core::Expected<SourcePacket> packet = co_await core::await_on(
          executor(), demux_.next(token.context.cancel, token.context.epoch));
      if (!packet) {
        if (packet.error() == ErrorCode::cancelled || token.cancelled()) {
          co_return VideoResult::cancelled();
        }
        if (packet.error() == ErrorCode::container_eof) {
          co_return VideoResult::end_of_stream();
        }
        co_return VideoResult::failed(StageError::execution_failed);
      }
      if (!packet.value().packet.is_key_frame) {
        continue;
      }
      if (!decoder_->flush().ok()) {
        co_return VideoResult::failed(StageError::execution_failed);
      }
      flush_count_.fetch_add(1, std::memory_order_relaxed);
      if (!decoder_->submit_packet(packet.value().packet).ok()) {
        co_return VideoResult::failed(StageError::execution_failed);
      }
      core::Expected<hal::DecodedFrame> decoded = co_await decoder_->retrieve(token);
      if (!decoded && decoded.error() == ErrorCode::not_ready) {
        static_cast<void>(decoder_->signal_end_of_stream());
        decoded = co_await decoder_->retrieve(token);
      }
      if (decoder_->flush().ok()) {
        flush_count_.fetch_add(1, std::memory_order_relaxed);
      }
      // 后续若切换回精确播放/抽帧，强制重新建段避免残留状态。
      have_epoch_ = false;
      if (!decoded) {
        if (decoded.error() == ErrorCode::cancelled || token.cancelled()) {
          co_return VideoResult::cancelled();
        }
        co_return VideoResult::failed(StageError::execution_failed);
      }
      if (trace_scrub_enabled() && token.scrub.active) {
        std::fprintf(stderr,
                     "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=KEYFRAME "
                     "decoded_pts=%.3fs\n",
                     static_cast<unsigned long long>(token.context.epoch),
                     static_cast<double>(token.timeline_ts.count()) / 1e9,
                     static_cast<double>(source_ts.count()) / 1e9,
                     static_cast<double>(decoded.value().pts.count()) / 1e9);
      }
      co_return VideoResult::success(std::move(decoded.value().frame));
    }
    co_return VideoResult::missing();
  }

  std::size_t packets = 0;
  std::size_t probes = 0;
  std::size_t inline_packets = 0;
  std::size_t decoded_in_token = 0;
  const std::size_t scrub_frame_budget = std::max<std::size_t>(1U, config_.scrub.max_decode_frames);
  for (;;) {
    if (token.cancelled()) {
      co_return VideoResult::cancelled();
    }

    // Scrub 预算熔断 / 软过期提前收尾：已解出可用帧且达到单拍预算或被新落点覆盖时，
    // 立刻吐出当前最佳帧，防止超长 GOP 拖动占死解码器。
    if (token.scrub.active && decoded_in_token > 0 &&
        (decoded_in_token >= scrub_frame_budget || token.stale())) {
      if (std::optional<hal::DecodedFrame> best =
              reorder_.take_for(source_ts, kSelectionTolerance, direction, hold, /*force=*/true)) {
        gop_seek_armed_ = true;
        if (trace_scrub_enabled() && token.scrub.active) {
          std::fprintf(stderr,
                       "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=BUDGET "
                       "decoded_pts=%.3fs decoded=%zu\n",
                       static_cast<unsigned long long>(token.context.epoch),
                       static_cast<double>(token.timeline_ts.count()) / 1e9,
                       static_cast<double>(source_ts.count()) / 1e9,
                       static_cast<double>(best->pts.count()) / 1e9, decoded_in_token);
        }
        co_return VideoResult::success(std::move(best->frame));
      }
    }

    // 长解码 token 周期性真实让出一次，回收同步恢复链累积的 C 栈帧。
    if (inline_packets >= kMaxInlinePacketsBeforeYield) {
      inline_packets = 0;
      co_await RescheduleAwaiter{executor()};
      if (token.cancelled()) {
        co_return VideoResult::cancelled();
      }
    }

    // 素材耗尽后不再按「目标 > 最后一帧 pts」提前判 EOS：帧的呈现区间一直
    // 覆盖到下一帧起点，clip 末尾的目标仍应由最后一帧回答；提前 EOS 会让该轨
    // 在交界拍丢层（合成只剩其它轨与黑底）。确实没有可用帧时，take_for 返回
    // 空，由下方的 demux_exhausted_ 分支收尾。

    if (std::optional<hal::DecodedFrame> frame =
            reorder_.take_for(source_ts, kSelectionTolerance, direction, hold,
                              demux_exhausted_ || probes >= kReorderProbeLimit)) {
      gop_seek_armed_ = true;
      if (trace_scrub_enabled() && token.scrub.active) {
        std::fprintf(stderr,
                     "[scrub-decode] epoch=%llu target_tl=%.3fs target_src=%.3fs mode=EXACT "
                     "decoded_pts=%.3fs decoded=%zu probes=%zu\n",
                     static_cast<unsigned long long>(token.context.epoch),
                     static_cast<double>(token.timeline_ts.count()) / 1e9,
                     static_cast<double>(source_ts.count()) / 1e9,
                     static_cast<double>(frame->pts.count()) / 1e9, decoded_in_token, probes);
      }
      co_return VideoResult::success(std::move(frame->frame));
    }

    // 倒放回退：
    // 1. 目标早于当前段实际最早产出帧（越出本 GOP）：回退到前一关键帧；
    // 2. 长 GOP 下缓冲因内存/帧数预算淘汰了头部早帧，且目标确实落在当前保留窗口之前
    //    （frames_ 为空或 source_ts + 容差 < earliest_pts），且本段已推进到/越过目标（或已耗尽）：
    //    触发子窗口回退，重新从当前关键帧解码到目标，只留靠近目标的有界窗口，彻底杜绝 OOM。
    //    注意：必须确认目标早于当前保留窗口，否则回退后重新解码到目标附近、仅差几百纳秒未达
    //    安全点时，会因 evicted_max_pts_ 非空且 gop_seek_armed_==false 误判 EOS 导致黑帧。
    const bool below_segment_start =
        segment_start_pts_.has_value() && source_ts + kSelectionTolerance < *segment_start_pts_;
    const std::optional<std::chrono::nanoseconds> earliest_cached = reorder_.earliest_pts();
    const bool target_below_cached =
        !earliest_cached.has_value() || source_ts + kSelectionTolerance < *earliest_cached;
    const bool evicted_before_target =
        reorder_.evicted_max_pts().has_value() && target_below_cached &&
        (demux_exhausted_ || (last_decoded_pts_.has_value() &&
                              *last_decoded_pts_ + kSelectionTolerance >= source_ts));
    if (reversed && (below_segment_start || evicted_before_target)) {
      // 同一次定位后仍拿不到更早的帧，说明素材前部没有可用帧，按 EOS 收尾。
      if (!gop_seek_armed_) {
        co_return VideoResult::end_of_stream();
      }
      gop_seek_armed_ = false;
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        stream_continuity_broken_ = true;
        co_return VideoResult::failed(StageError::execution_failed);
      }
      flush_count_.fetch_add(1, std::memory_order_relaxed);
      reorder_.clear();
      demux_exhausted_ = false;
      stream_continuity_broken_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
      packets = 0;
      probes = 0;
      const core::Status sought = co_await core::await_on(executor(), demux_.seek(source_ts));
      if (!sought.ok()) {
        if (sought.error() == ErrorCode::cancelled || token.cancelled()) {
          co_return VideoResult::cancelled();
        }
        co_return VideoResult::failed(StageError::execution_failed);
      }
      continue;
    }

    // 定位/换段后，本段最早产出帧仍晚于目标：该 target 不可能有帧。
    // 正放继续读只会把素材整体推进到目标之后（开头缺口）；倒放则已到素材低位。
    if (below_segment_start) {
      co_return reversed ? VideoResult::end_of_stream() : VideoResult::missing();
    }

    // 正放同代次下，若重排缓冲（含保留帧）已整体越过目标且经探测确认不会再有更早 B 帧到达，
    // 说明更早帧已被前一个更高目标裁剪；继续读包只会一路扫到 EOF 破坏后续播放。
    const std::optional<std::chrono::nanoseconds> min_available = reorder_.min_available_pts();
    if (!reversed && min_available.has_value() &&
        source_ts + kSelectionTolerance < *min_available &&
        probes >= kReorderProbeLimit) {
      co_return VideoResult::missing();
    }

    if (demux_exhausted_) {
      // 流已结束且没有不晚于目标的帧：该素材此后无帧。
      co_return VideoResult::end_of_stream();
    }

    if (packets >= config_.max_packets_per_token) {
      // 坏流保护：避免单个 token 无限推进；按缺失处理，交给失败隔离。
      co_return VideoResult::missing();
    }
    ++packets;
    ++inline_packets;

    // 取包是异步的：容器 IO 在独立执行器上预读，解码线程不因等 IO 而阻塞。
    core::Expected<SourcePacket> packet = co_await core::await_on(
        executor(), demux_.next(token.context.cancel, token.context.epoch));
    if (!packet) {
      if (packet.error() == ErrorCode::cancelled || token.cancelled()) {
        co_return VideoResult::cancelled();
      }
      if (packet.error() == ErrorCode::container_eof) {
        // 容器到达末尾：通知解码器进入排空模式（如 avcodec_send_packet(nullptr)），
        // 把内部 DPB 缓冲的尾帧全部刷出送进 reorder_，再标记流结束。
        stream_continuity_broken_ = true;
        if (const core::Status signalled = decoder_->signal_end_of_stream(); !signalled.ok()) {
          co_return VideoResult::failed(StageError::execution_failed);
        }
        for (;;) {
          core::Expected<hal::DecodedFrame> decoded = co_await decoder_->retrieve(token);
          if (!decoded) {
            const ErrorCode error = decoded.error();
            if (error == ErrorCode::not_ready || error == ErrorCode::invalid_argument ||
                error == ErrorCode::container_eof) {
              break;
            }
            if (error == ErrorCode::cancelled) {
              co_return VideoResult::cancelled();
            }
            co_return VideoResult::failed(StageError::execution_failed);
          }
          const std::chrono::nanoseconds decoded_pts = decoded.value().pts;
          if (!segment_start_pts_.has_value() || decoded_pts < *segment_start_pts_) {
            segment_start_pts_ = decoded_pts;
          }
          if (!last_decoded_pts_.has_value() || decoded_pts > *last_decoded_pts_) {
            last_decoded_pts_ = decoded_pts;
          }
          reorder_.push(std::move(decoded.value()));
          if (!reversed) {
            reorder_.prune_forward(source_ts + kSelectionTolerance);
          }
          if (token.cancelled()) {
            co_return VideoResult::cancelled();
          }
        }
        demux_exhausted_ = true;
        reorder_.mark_end();
        continue;
      }
      co_return VideoResult::failed(StageError::execution_failed);
    }

    if (token.cancelled()) {
      // 该包已从 demux 取出但未提交解码器：流出现缺口，禁止免 flush 续解。
      stream_continuity_broken_ = true;
      co_return VideoResult::cancelled();
    }

    if (packet.value().discontinuity) {
      // 不连续：旧参考帧不可再用，flush + 清空重排缓冲后从新段继续。
      const core::Status flushed = decoder_->flush();
      if (!flushed.ok()) {
        stream_continuity_broken_ = true;
        co_return VideoResult::failed(StageError::execution_failed);
      }
      flush_count_.fetch_add(1, std::memory_order_relaxed);
      reorder_.clear();
      stream_continuity_broken_ = false;
      segment_start_pts_.reset();
      last_decoded_pts_.reset();
    }

    if (!decoder_->submit_packet(packet.value().packet).ok()) {
      stream_continuity_broken_ = true;
      co_return VideoResult::failed(StageError::execution_failed);
    }

    // 把解码器当前可产出的帧全部取出；not_ready 表示需要更多包。
    for (;;) {
      core::Expected<hal::DecodedFrame> decoded = co_await decoder_->retrieve(token);
      if (!decoded) {
        const ErrorCode error = decoded.error();
        if (error == ErrorCode::not_ready || error == ErrorCode::invalid_argument ||
            error == ErrorCode::container_eof) {
          break;
        }
        stream_continuity_broken_ = true;
        if (error == ErrorCode::cancelled) {
          co_return VideoResult::cancelled();
        }
        co_return VideoResult::failed(StageError::execution_failed);
      }
      const std::chrono::nanoseconds decoded_pts = decoded.value().pts;
      // 以解码器实际产出帧的最小 pts 作为本段起点：兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
      if (!segment_start_pts_.has_value() || decoded_pts < *segment_start_pts_) {
        segment_start_pts_ = decoded_pts;
      }
      if (!last_decoded_pts_.has_value() || decoded_pts > *last_decoded_pts_) {
        last_decoded_pts_ = decoded_pts;
      }
      ++decoded_in_token;
      reorder_.push(std::move(decoded.value()));
      if (!reversed) {
        reorder_.prune_forward(source_ts + kSelectionTolerance);
      }
      if (token.cancelled()) {
        stream_continuity_broken_ = true;
        co_return VideoResult::cancelled();
      }
    }
    // 本拍又前进了一个包：探测预算用于确认目标帧确实不会再来。
    ++probes;
  }
}

bool trace_scrub_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MEDIAFLOW_TRACE_SCRUB");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

}  // namespace mediaflow::pipeline
