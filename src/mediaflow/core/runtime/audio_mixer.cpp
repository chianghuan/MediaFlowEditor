// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_mixer.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

#include "mediaflow/core/coroutine/when_all.hpp"
#include "mediaflow/core/runtime/run_on.hpp"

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

AudioMixer::AudioMixer(std::string_view name, Executor& executor)
    : name_(name), executor_(executor) {}

Task<AudioResult> AudioMixer::mix(const AudioRequest& request, std::vector<TrackId> tracks,
                                  TrackPullFn pull_track) {
  return run_on<AudioResult>(
      executor_, request, name_, metrics(),
      [this, &request, track_list = std::move(tracks),
       pull = std::move(pull_track)]() mutable -> Task<AudioResult> {
        co_return co_await mix_on_executor(request, track_list, pull);
      });
}

Task<AudioResult> AudioMixer::mix_on_executor(const AudioRequest& request,
                                              const std::vector<TrackId>& tracks,
                                              const TrackPullFn& pull_track) {
  if (!request.output_format.valid() || request.range.empty()) {
    co_return AudioResult::failed(ExecError::invalid_state);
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
  sub_requests.reserve(tracks.size());
  tasks.reserve(tracks.size());

  for (TrackId track : tracks) {
    if (!track_active_in_audio(request, track)) {
      continue;
    }
    if (!pull_track) {
      co_return AudioResult::failed(ExecError::invalid_state);
    }
    sub_requests.push_back(sub_request_for(request, track));
    tasks.push_back(pull_track(track, sub_requests.back()));
  }

  if (!tasks.empty()) {
    PhaseTimer upstream(metrics());
    std::vector<AudioResult> results = co_await when_all_on(executor_, std::move(tasks));
    upstream.record(WaitPhase::upstream, name_, request.context);
    if (request.cancelled()) {
      co_return AudioResult::cancelled();
    }

    const std::uint32_t channels = request.output_format.channel_count;
    const std::size_t frames = static_cast<std::size_t>(request.range.frames);

    for (const AudioResult& track_result : results) {
      if (track_result.status == ExecStatus::failed) {
        co_return AudioResult::failed(track_result.error);
      }
      if (track_result.status != ExecStatus::ok || !track_result.samples.valid()) {
        continue;
      }
      if (track_result.samples.format.channel_count != channels ||
          static_cast<std::size_t>(track_result.samples.frames) != frames) {
        co_return AudioResult::failed(ExecError::execution_failed);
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
