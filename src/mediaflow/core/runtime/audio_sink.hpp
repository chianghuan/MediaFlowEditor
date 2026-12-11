// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频双汇点（实时预览 Sink 与离线导出 Sink，经 core::run_on 切到音频输出执行器运行）：
// - 上游轨道解码与混音完全共享，仅最末端分叉；
// - 在本边界将管线内部的 planar float32 转为设备/编码器需要的 interleaved float32；
// - RealtimeAudioSink 只在预渲染线程写 SpscAudioRingBuffer，绝不阻塞设备回调。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/audio_request.hpp"
#include "mediaflow/core/runtime/spsc_audio_ring.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

// 离线音频提交契约（导出路径接入 AudioEncoder / Muxer）。
class IAudioCommitter {
 public:
  virtual ~IAudioCommitter() = default;
  virtual Status commit(const AudioRequest& request, std::span<const float> interleaved_pcm,
                        std::size_t frames) = 0;
};

// 实时预渲染汇点：把混音块转为 interleaved float32 并写入无锁 SPSC 环缓。
class RealtimeAudioSink final {
 public:
  RealtimeAudioSink(std::string_view name, Executor& executor, SpscAudioRingBuffer& ring);

  RealtimeAudioSink(const RealtimeAudioSink&) = delete;
  RealtimeAudioSink& operator=(const RealtimeAudioSink&) = delete;

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }

  void set_metrics(Metrics* metrics) noexcept {
    metrics_.store(metrics, std::memory_order_release);
  }
  Metrics* metrics() const noexcept { return metrics_.load(std::memory_order_acquire); }

  Task<AudioResult> consume(const AudioRequest& request, AudioResult upstream);

  std::size_t written_blocks() const noexcept { return written_blocks_; }
  std::uint64_t written_frames() const noexcept { return written_frames_; }
  std::uint64_t nonzero_samples() const noexcept { return nonzero_samples_; }

 private:
  AudioResult consume_on_executor(const AudioRequest& request, AudioResult upstream);

  std::string name_;
  Executor& executor_;
  std::atomic<Metrics*> metrics_{nullptr};
  SpscAudioRingBuffer& ring_;
  std::vector<float> scratch_interleaved_;
  std::size_t written_blocks_ = 0;
  std::uint64_t written_frames_ = 0;
  std::uint64_t nonzero_samples_ = 0;
};

// 离线导出汇点：把混音块转为 interleaved float32 按序提交给 IAudioCommitter。
class OfflineAudioSink final {
 public:
  OfflineAudioSink(std::string_view name, Executor& executor, IAudioCommitter& committer);

  OfflineAudioSink(const OfflineAudioSink&) = delete;
  OfflineAudioSink& operator=(const OfflineAudioSink&) = delete;

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }

  void set_metrics(Metrics* metrics) noexcept {
    metrics_.store(metrics, std::memory_order_release);
  }
  Metrics* metrics() const noexcept { return metrics_.load(std::memory_order_acquire); }

  Task<AudioResult> consume(const AudioRequest& request, AudioResult upstream);

  std::size_t committed_blocks() const noexcept { return committed_blocks_; }
  std::uint64_t committed_frames() const noexcept { return committed_frames_; }

 private:
  AudioResult consume_on_executor(const AudioRequest& request, AudioResult upstream);

  std::string name_;
  Executor& executor_;
  std::atomic<Metrics*> metrics_{nullptr};
  IAudioCommitter& committer_;
  std::vector<float> scratch_interleaved_;
  std::size_t committed_blocks_ = 0;
  std::uint64_t committed_frames_ = 0;
};

}  // namespace mediaflow::core
