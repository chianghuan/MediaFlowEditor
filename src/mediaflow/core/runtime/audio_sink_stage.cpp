// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_sink_stage.hpp"

#include <cmath>
#include <utility>

namespace mediaflow::core {
namespace {

std::uint64_t planar_to_interleaved(const AudioBlock& block, std::vector<float>& out) {
  const std::uint32_t channels = block.format.channel_count;
  const std::size_t frames = static_cast<std::size_t>(block.frames);
  out.resize(frames * static_cast<std::size_t>(channels));

  std::uint64_t nonzero = 0;
  for (std::size_t i = 0; i < frames; ++i) {
    for (std::uint32_t c = 0; c < channels; ++c) {
      const float sample = block.channel_data(c)[i];
      out[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(c)] = sample;
      if (std::fabs(sample) > 1e-7F) {
        ++nonzero;
      }
    }
  }
  return nonzero;
}

}  // namespace

RealtimeAudioSinkStage::RealtimeAudioSinkStage(std::string_view name, Executor& executor,
                                               SpscAudioRingBuffer& ring)
    : AudioStage(name, executor), ring_(ring) {}

Task<AudioResult> RealtimeAudioSinkStage::on_execute(const AudioRequest& request) {
  if (inputs().size() != 1) {
    co_return AudioResult::failed(StageError::invalid_flow);
  }
  if (request.cancelled()) {
    co_return AudioResult::cancelled();
  }

  AudioResult upstream = co_await execute_input(0, request);
  if (upstream.status != StageStatus::ok) {
    co_return upstream;
  }
  if (request.cancelled() || request.context.epoch != ring_.epoch()) {
    co_return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    co_return AudioResult::failed(StageError::execution_failed);
  }

  const std::uint64_t nonzero = planar_to_interleaved(upstream.samples, scratch_interleaved_);
  const std::size_t written = ring_.write(scratch_interleaved_, request.context.epoch);
  if (written == 0 && request.context.epoch != ring_.epoch()) {
    co_return AudioResult::cancelled();
  }

  ++written_blocks_;
  written_frames_ += written;
  nonzero_samples_ += nonzero;
  co_return upstream;
}

OfflineAudioSinkStage::OfflineAudioSinkStage(std::string_view name, Executor& executor,
                                             IAudioCommitter& committer)
    : AudioStage(name, executor), committer_(committer) {}

Task<AudioResult> OfflineAudioSinkStage::on_execute(const AudioRequest& request) {
  if (inputs().size() != 1) {
    co_return AudioResult::failed(StageError::invalid_flow);
  }
  if (request.cancelled()) {
    co_return AudioResult::cancelled();
  }

  AudioResult upstream = co_await execute_input(0, request);
  if (upstream.status != StageStatus::ok) {
    co_return upstream;
  }
  if (request.cancelled()) {
    co_return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    co_return AudioResult::failed(StageError::execution_failed);
  }

  (void)planar_to_interleaved(upstream.samples, scratch_interleaved_);
  const std::size_t frames = static_cast<std::size_t>(upstream.samples.frames);
  const Status status = committer_.commit(request, scratch_interleaved_, frames);
  if (!status.ok()) {
    co_return AudioResult::failed(StageError::execution_failed);
  }

  ++committed_blocks_;
  committed_frames_ += frames;
  co_return upstream;
}

}  // namespace mediaflow::core
