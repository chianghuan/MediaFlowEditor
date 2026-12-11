// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频图装配单元：按音频轨道建解码与重采样链，末端混音并接入实时 SPSC 环缓或离线导出汇点。
//
// 读取策略：
// - 每条音频轨独占独立的音频 MediaStreamReader（仅订阅 audio 流，视频流 AVDISCARD_ALL 丢弃），
//   彻底避免与 VideoFlow 争抢容器游标或被视频 IO/解码抖动拖入欠载；
// - 倒放采用 2 秒有界正向解码滑窗（Chunked Reverse Window），支持任意时长音频流畅倒放
//   且内存恒定 < 2MB，不依赖全量 PCM 缓存。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "mediaflow/core/runtime/audio_flow.hpp"
#include "mediaflow/core/runtime/audio_sink_stage.hpp"
#include "mediaflow/core/runtime/spsc_audio_ring.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/epoch_barrier.hpp"

namespace mediaflow::editor {

class AudioTrackStage;

struct AudioFlowConfig {
  core::AudioFormat output_format{48000, 2};
  // 实时环缓容量（默认 300ms @ 48kHz = 14400 帧），留足抗抖动余量防止欠载破音。
  std::size_t ring_capacity_frames = 14400;
};

class AudioFlow final : public FlowEpochParticipant {
 public:
  // 实时预览模式：拥有内部无锁 SpscAudioRingBuffer，由 RealtimeAudioSinkStage 写入。
  AudioFlow(EditorRuntime& runtime, AudioFlowConfig config = {});
  // 离线导出模式：复用完全相同的轨道解码/转换/混音阶段，末端接入 OfflineAudioSinkStage。
  AudioFlow(EditorRuntime& runtime, core::IAudioCommitter& committer, AudioFlowConfig config = {});
  ~AudioFlow() override;

  AudioFlow(const AudioFlow&) = delete;
  AudioFlow& operator=(const AudioFlow&) = delete;

  // 首次构建或按内容结构增量重建；仅装配音频轨道。
  core::AudioFlowUpdateResult compile(const PlayerContent& content);

  // 末端 Sink 原位热替换（不销毁任何 AudioTrackStage 及其独占 Reader / Decoder）。
  core::Status attach_realtime_sink();
  core::Status attach_offline_sink(core::IAudioCommitter& committer);
  void detach_sink() noexcept;

  void shutdown() noexcept;

  // 主动打断各音频轨独占 Reader 上的阻塞 IO（可跨线程调用）。
  void abort_in_flight() noexcept;

  core::AudioFlowGraph& flow() noexcept { return compiler_->flow(); }
  core::AudioFormat format() const noexcept { return config_.output_format; }
  bool has_tracks() const noexcept { return !tracks_.empty(); }
  std::size_t track_count() const noexcept { return tracks_.size(); }

  // 实时模式可用；离线导出模式返回 nullptr。
  core::SpscAudioRingBuffer* ring() noexcept { return ring_.get(); }
  const core::SpscAudioRingBuffer* ring() const noexcept { return ring_.get(); }
  core::RealtimeAudioSinkStage* realtime_sink() const noexcept { return realtime_sink_; }
  core::OfflineAudioSinkStage* offline_sink() const noexcept { return offline_sink_; }

  // ---- FlowEpochParticipant -------------------------------------------
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  void resume(std::uint64_t epoch) override;

  // 各音频轨独立打断在途读并复位 Reader，不触碰视频 Reader。
  core::Status position_sources(std::uint64_t epoch, std::chrono::nanoseconds target);

  // 为给定输出样本区间构造完整的 AudioRequest（含时间线切片、音量/静音与代次快照）。
  core::AudioRequest make_request(core::SampleRange range, std::uint64_t epoch,
                                  core::CancelView cancel, double transport_speed,
                                  float master_gain, bool master_muted) const;

 private:
  core::AudioStage* create_chain(core::AudioFlowBuilder& builder, core::TrackId track);
  core::AudioStage* create_mixer(core::AudioFlowBuilder& builder,
                                 const std::vector<core::TrackId>& tracks);
  core::AudioStage* create_sink(core::AudioFlowBuilder& builder, core::AudioStage& mixer);

  EditorRuntime& runtime_;
  AudioFlowConfig config_;
  core::IAudioCommitter* offline_committer_ = nullptr;
  std::unique_ptr<core::SpscAudioRingBuffer> ring_;
  PlayerContent content_snapshot_;
  std::map<core::TrackId, AudioTrackStage*> tracks_;
  std::unique_ptr<core::AudioFlowCompiler> compiler_;
  core::RealtimeAudioSinkStage* realtime_sink_ = nullptr;
  core::OfflineAudioSinkStage* offline_sink_ = nullptr;
};

}  // namespace mediaflow::editor
