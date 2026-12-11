// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// ClipDecoder：视频片段解码器（RenderPlan + run_on 架构下的核心解码单元）。
//
// 契约：
// 1. 通过 core::run_on() 独立获得三道硬取消门、执行器切换与 PhaseTimer 耗时埋点；
//    与上游 ClipDemuxer 直接组合。
// 2. 解码器实例由构造注入并持久持有，跨 token 复用；configure 只做一次。
// 3. 压缩包按解码顺序从 ClipDemuxer 取，解码产物经 FrameReorderBuffer
//    按呈现顺序（pts）释放；每个 token 至多产出一帧。
// 4. epoch 变更（seek）、换片段/素材/方向都走 decoder.flush() + 重排缓冲清空；
//    失败映射为 ExecStatus::failed，不销毁解码器、不中断其它片段。
// 5. 解码目标由显式传入的 ClipRequest::source_ts 给出（未传时退回 token.timeline_ts）；
//    片段已越过 source_out 时返回 no_material，素材物理耗尽时返回 end_of_stream。
// 6. 倒放复用正放的选择规则（pts <= source_ts 最近一帧），数据获取按 GOP 回退；
//    重排缓冲始终保留当前帧：倒放、变速 < 1 与源帧率低于输出帧率都会重复请求同一帧。

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/video_result.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/pipeline/clip_demuxer.hpp"
#include "mediaflow/pipeline/frame_reorder.hpp"
#include "mediaflow/pipeline/scrub_planner.hpp"

namespace mediaflow::pipeline {

struct ClipDecoderConfig {
  // configure 参数（尺寸 / 帧率 / 参数集 / 输出色彩）。
  hal::DecoderConfig decoder;
  // 单个 token 最多向解码器提交的包数，防止坏流导致无限推进。
  std::size_t max_packets_per_token = 4096;
  // 重排与倒放帧缓存预算：限制内存与帧数上界，防止长 GOP 倒放 OOM。
  FrameReorderBuffer::Budget reorder_budget{};
  // Scrub 拖动解码策略预算（最大前向续解帧数与单 token 解码上限）。
  ScrubDecodeConfig scrub{};
};

// 解码器游标快照（线程安全只读）：供控制面判断新代次是否与当前解码流处于同一 GOP 内。
struct DecodeCursorSnapshot {
  bool active = false;
  bool can_continue_forward = false;
  bool has_clip = false;
  core::ClipId clip_id = 0;
  core::SourceId source = 0;
  bool reversed = false;
  bool exhausted = false;
  bool has_evicted = false;
  std::optional<std::chrono::nanoseconds> earliest_cached_pts;
  std::optional<std::chrono::nanoseconds> last_decoded_pts;
};

class ClipDecoder final {
 public:
  ClipDecoder(std::string_view name, core::Executor& executor,
              std::unique_ptr<hal::IVideoDecoder> decoder, ClipDemuxer& demux,
              ClipDecoderConfig config);
  ~ClipDecoder() = default;

  ClipDecoder(const ClipDecoder&) = delete;
  ClipDecoder& operator=(const ClipDecoder&) = delete;

  // 在专属解码执行器上受 run_on 治理（三道硬取消门 + PhaseTimer）解码一帧。
  // 生产路径显式传入本片段的 ClipRequest；未传时按 token.timeline_ts 直接解码。
  core::Task<core::VideoResult> decode(
      const core::VideoToken& token,
      std::optional<core::ClipRequest> request = std::nullopt);

  std::string_view name() const noexcept { return name_; }
  core::Executor& executor() noexcept { return executor_; }
  void set_metrics(const core::Metrics* metrics) noexcept { metrics_ = metrics; }

  const ClipDecoderConfig& config() const noexcept { return config_; }
  hal::IVideoDecoder& decoder() noexcept { return *decoder_; }
  std::size_t reorder_cached_frames() const noexcept { return reorder_.size(); }
  std::size_t reorder_cached_bytes() const noexcept { return reorder_.cached_bytes(); }
  DecodeCursorSnapshot cursor_snapshot() const noexcept;
  std::uint64_t flush_count() const noexcept {
    return flush_count_.load(std::memory_order_relaxed);
  }

 private:
  core::Task<core::VideoResult> decode_on_executor(const core::VideoToken& token,
                                                   std::optional<core::ClipRequest> request);
  void publish_cursor() noexcept;

  std::string name_;
  core::Executor& executor_;
  const core::Metrics* metrics_ = nullptr;

  std::unique_ptr<hal::IVideoDecoder> decoder_;
  ClipDemuxer& demux_;
  ClipDecoderConfig config_;
  FrameReorderBuffer reorder_;

  bool configured_ = false;
  bool have_epoch_ = false;
  std::uint64_t epoch_ = 0;
  bool demux_exhausted_ = false;
  // 流连续性是否已被破坏（已取包但取消丢弃、已进入 EOS drain、解码提交/取帧中途失败等）；
  // 为 true 时禁止同 GOP 免 flush 续解，下一次代次变更强制硬复位。
  bool stream_continuity_broken_ = false;
  std::atomic<std::uint64_t> flush_count_{0};
  mutable std::mutex cursor_mutex_;
  DecodeCursorSnapshot cursor_snapshot_{};
  // 当前素材请求：换片段 / 换素材 / 换方向时重置解码会话。
  std::optional<core::ClipRequest> request_;
  // 当前段（seek 或换段后）解码器实际产出的最小呈现时刻；用于判定目标时刻早于本段，
  // 兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
  std::optional<std::chrono::nanoseconds> segment_start_pts_;
  // 当前段已经解出的最大呈现时刻；倒放据此判断需要回退到前一 GOP。
  std::optional<std::chrono::nanoseconds> last_decoded_pts_;
  // 倒放 GOP 回退的 seek 许可：每次成功产出帧后重新允许，防止落点异常时
  // （seek 后段起点仍晚于目标）无限重试。
  bool gop_seek_armed_ = true;

  // 同一时刻只允许一个 token 在解码器内推进：解码器的 epoch/重排缓冲/取包都不
  // 支持重入，而 strand 在协程挂起时会让出，其它 token 会落在同一段代码上。
  // 分属其它 strand 的片段或渲染算子不受此锁影响，仍可与解码并行（流水线重叠）。
  class ExecutionLock {
   public:
    explicit ExecutionLock(core::Executor& executor) : executor_(executor) {}

    class Waiter {
     public:
      explicit Waiter(ExecutionLock& lock) : lock_(lock) {}
      bool await_ready() const noexcept { return lock_.try_acquire(); }
      void await_suspend(std::coroutine_handle<> handle) { lock_.enqueue(handle); }
      void await_resume() const noexcept {}

     private:
      ExecutionLock& lock_;
    };

    // RAII：持有者协程结束（含取消）时把锁交给队首等待者。
    class Guard {
     public:
      explicit Guard(ExecutionLock& lock) : lock_(lock) {}
      ~Guard() { lock_.release(); }
      Guard(const Guard&) = delete;
      Guard& operator=(const Guard&) = delete;

     private:
      ExecutionLock& lock_;
    };

    Waiter acquire() noexcept { return Waiter{*this}; }

   private:
    bool try_acquire() noexcept {
      if (held_) {
        return false;
      }
      held_ = true;
      return true;
    }

    void enqueue(std::coroutine_handle<> handle) { waiters_.push_back(handle); }

    void release() {
      if (waiters_.empty()) {
        held_ = false;
        return;
      }
      // 直接交接：保持 held_，恢复下一位持有者后由它结束释放。
      std::coroutine_handle<> next = waiters_.front();
      waiters_.pop_front();
      executor_.post(next);
    }

    core::Executor& executor_;
    bool held_ = false;
    std::deque<std::coroutine_handle<>> waiters_;
  };

  ExecutionLock execution_lock_{executor_};
};

}  // namespace mediaflow::pipeline
