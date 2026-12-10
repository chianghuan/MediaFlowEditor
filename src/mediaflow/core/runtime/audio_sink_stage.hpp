// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频双汇点（实时预览 Sink 与离线导出 Sink）：
// - 上游阶段（Source/Decode/Convert/Effect/Mix）完全共享，仅最末端分叉；
// - 在本边界将图内部的 planar float32 转为设备/编码器需要的 interleaved float32；
// - RealtimeAudioSinkStage 只在预渲染线程写 SpscAudioRingBuffer，绝不阻塞设备回调。

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/audio_stage.hpp"
#include "mediaflow/core/runtime/spsc_audio_ring.hpp"

namespace mediaflow::core {

// 离线音频提交契约（导出路径接入 AudioEncoder / Muxer）。
class IAudioCommitter {
 public:
  virtual ~IAudioCommitter() = default;
  virtual Status commit(const AudioRequest& request, std::span<const float> interleaved_pcm,
                        std::size_t frames) = 0;
};

// 实时预渲染汇点：把混音块转为 interleaved float32 并写入无锁 SPSC 环缓。
class RealtimeAudioSinkStage final : public AudioStage {
 public:
  RealtimeAudioSinkStage(std::string_view name, Executor& executor, SpscAudioRingBuffer& ring);

  std::size_t written_blocks() const noexcept { return written_blocks_; }
  std::uint64_t written_frames() const noexcept { return written_frames_; }
  std::uint64_t nonzero_samples() const noexcept { return nonzero_samples_; }

 protected:
  Task<AudioResult> on_execute(const AudioRequest& request) override;

 private:
  SpscAudioRingBuffer& ring_;
  std::vector<float> scratch_interleaved_;
  std::size_t written_blocks_ = 0;
  std::uint64_t written_frames_ = 0;
  std::uint64_t nonzero_samples_ = 0;
};

// 离线导出汇点：把混音块转为 interleaved float32 按序提交给 IAudioCommitter。
class OfflineAudioSinkStage final : public AudioStage {
 public:
  OfflineAudioSinkStage(std::string_view name, Executor& executor, IAudioCommitter& committer);

  std::size_t committed_blocks() const noexcept { return committed_blocks_; }
  std::uint64_t committed_frames() const noexcept { return committed_frames_; }

 protected:
  Task<AudioResult> on_execute(const AudioRequest& request) override;

 private:
  IAudioCommitter& committer_;
  std::vector<float> scratch_interleaved_;
  std::size_t committed_blocks_ = 0;
  std::uint64_t committed_frames_ = 0;
};

}  // namespace mediaflow::core
