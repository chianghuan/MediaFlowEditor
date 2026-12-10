// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_mix_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

#include "mediaflow/core/coroutine/when_all.hpp"

namespace mediaflow::core {
namespace {

bool track_active_in_audio(const AudioRequest& request, TrackId track) noexcept {
  if (request.clip_plan) {
    return std::find(request.active_tracks.begin(), request.active_tracks.end(), track) !=
           request.active_tracks.end();
  }
  if (request.active_tracks.empty()) {
    return true;
  }
  return std::find(request.active_tracks.begin(), request.active_tracks.end(), track) !=
         request.active_tracks.end();
}

AudioRequest sub_request_for(const AudioRequest& request, TrackId track) {
  AudioRequest sub = request;
  sub.active_tracks.assign(1, track);
  if (request.clip_plan) {
    sub.clips.clear();
    for (const AudioClipRequest& clip : request.clips) {
      if (clip.track == track) {
        sub.clips.push_back(clip);
      }
    }
  }
  return sub;
}

}  // namespace

AudioMixStage::AudioMixStage(std::string_view name, Executor& executor,
                             std::vector<TrackId> tracks)
    : AudioStage(name, executor), tracks_(std::move(tracks)) {}

Task<AudioResult> AudioMixStage::on_execute(const AudioRequest& request) {
  if (inputs().size() != tracks_.size()) {
    co_return AudioResult::failed(StageError::invalid_flow);
  }
  if (!request.output_format.valid() || request.range.empty()) {
    co_return AudioResult::failed(StageError::invalid_flow);
  }
  if (request.cancelled()) {
    co_return AudioResult::cancelled();
  }

  AudioBlock mixed = AudioBlock::silence(request.output_format, request.range.frames);

  // 全局静音时仍返回等长静音块，跳过上游解码与混音开销。
  if (request.master_muted || request.master_gain <= 0.0F) {
    ++mixed_blocks_;
    co_return AudioResult::success(std::move(mixed), request.range);
  }

  std::vector<AudioRequest> sub_requests;
  std::vector<Task<AudioResult>> tasks;
  sub_requests.reserve(tracks_.size());
  tasks.reserve(tracks_.size());

  for (std::size_t index = 0; index < tracks_.size(); ++index) {
    if (!track_active_in_audio(request, tracks_[index])) {
      continue;
    }
    sub_requests.push_back(sub_request_for(request, tracks_[index]));
    tasks.push_back(inputs()[index]->execute(sub_requests.back()));
  }

  if (!tasks.empty()) {
    std::vector<AudioResult> results = co_await when_all_on(executor(), std::move(tasks));
    if (request.cancelled()) {
      co_return AudioResult::cancelled();
    }

    const std::uint32_t channels = request.output_format.channel_count;
    const std::size_t frames = static_cast<std::size_t>(request.range.frames);

    for (const AudioResult& track_result : results) {
      if (track_result.status == StageStatus::failed) {
        co_return AudioResult::failed(track_result.error);
      }
      if (track_result.status != StageStatus::ok || !track_result.samples.valid()) {
        continue;
      }
      if (track_result.samples.format.channel_count != channels ||
          static_cast<std::size_t>(track_result.samples.frames) != frames) {
        co_return AudioResult::failed(StageError::execution_failed);
      }
      for (std::uint32_t c = 0; c < channels; ++c) {
        float* dst = mixed.channel_data(c);
        const float* src = track_result.samples.channel_data(c);
        for (std::size_t i = 0; i < frames; ++i) {
          dst[i] += src[i];
        }
      }
    }
  }

  // 主增益与防削波钳制（[-1.0, 1.0]）。
  const float gain = request.master_gain;
  for (float& sample : mixed.samples) {
    sample = std::clamp(sample * gain, -1.0F, 1.0F);
  }

  ++mixed_blocks_;
  co_return AudioResult::success(std::move(mixed), request.range);
}

}  // namespace mediaflow::core
