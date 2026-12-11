// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_sink.hpp"

#include <cmath>
#include <utility>

#include "mediaflow/core/runtime/run_on.hpp"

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

RealtimeAudioSink::RealtimeAudioSink(std::string_view name, Executor& executor,
                                     SpscAudioRingBuffer& ring)
    : name_(name), executor_(executor), ring_(ring) {}

Task<AudioResult> RealtimeAudioSink::consume(const AudioRequest& request, AudioResult upstream) {
  return run_on<AudioResult>(
      executor_, request, name_, metrics(),
      [this, &request, res = std::move(upstream)]() mutable -> Task<AudioResult> {
        co_return consume_on_executor(request, std::move(res));
      });
}

AudioResult RealtimeAudioSink::consume_on_executor(const AudioRequest& request,
                                                   AudioResult upstream) {
  if (upstream.status != ExecStatus::ok) {
    return upstream;
  }
  if (request.cancelled() || request.context.epoch != ring_.epoch()) {
    return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  const std::uint64_t nonzero = planar_to_interleaved(upstream.samples, scratch_interleaved_);
  PhaseTimer present(metrics());
  const std::size_t written = ring_.write(scratch_interleaved_, request.context.epoch);
  present.record(WaitPhase::present, name_, request.context);
  if (written == 0 && request.context.epoch != ring_.epoch()) {
    return AudioResult::cancelled();
  }

  ++written_blocks_;
  written_frames_ += written;
  nonzero_samples_ += nonzero;
  return upstream;
}

OfflineAudioSink::OfflineAudioSink(std::string_view name, Executor& executor,
                                   IAudioCommitter& committer)
    : name_(name), executor_(executor), committer_(committer) {}

Task<AudioResult> OfflineAudioSink::consume(const AudioRequest& request, AudioResult upstream) {
  return run_on<AudioResult>(
      executor_, request, name_, metrics(),
      [this, &request, res = std::move(upstream)]() mutable -> Task<AudioResult> {
        co_return consume_on_executor(request, std::move(res));
      });
}

AudioResult OfflineAudioSink::consume_on_executor(const AudioRequest& request,
                                                  AudioResult upstream) {
  if (upstream.status != ExecStatus::ok) {
    return upstream;
  }
  if (request.cancelled()) {
    return AudioResult::cancelled();
  }
  if (!upstream.samples.valid()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  (void)planar_to_interleaved(upstream.samples, scratch_interleaved_);
  const std::size_t frames = static_cast<std::size_t>(upstream.samples.frames);
  PhaseTimer present(metrics());
  const Status status = committer_.commit(request, scratch_interleaved_, frames);
  present.record(WaitPhase::present, name_, request.context);
  if (!status.ok()) {
    return AudioResult::failed(ExecError::execution_failed);
  }

  ++committed_blocks_;
  committed_frames_ += frames;
  return upstream;
}

}  // namespace mediaflow::core
