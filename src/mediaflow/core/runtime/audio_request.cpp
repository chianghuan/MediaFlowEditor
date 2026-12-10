// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/audio_request.hpp"

#include <algorithm>

namespace mediaflow::core {

std::vector<AudioClipRequest> resolve_audio_clip_requests(const Timeline& audio_timeline,
                                                          SampleRange range,
                                                          AudioFormat output_format,
                                                          double transport_speed) {
  std::vector<AudioClipRequest> requests;
  if (range.empty() || !output_format.valid()) {
    return requests;
  }

  const std::chrono::nanoseconds block_start_ts =
      sample_to_time(range.start, output_format.sample_rate);
  const std::chrono::nanoseconds block_end_ts =
      sample_to_time(range.end(), output_format.sample_rate);
  const double effective_transport = transport_speed > 0.0 ? transport_speed : 1.0;

  for (const Clip& clip : audio_timeline.clips()) {
    if (clip.offline || clip.volume <= 0.0F) {
      continue;
    }
    const Timestamp start_ts = clip.timeline_start;
    const Timestamp end_ts = clip_end(clip);
    if (end_ts <= block_start_ts || start_ts >= block_end_ts) {
      continue;
    }

    const std::int64_t clip_start_sample = time_to_sample(start_ts, output_format.sample_rate);
    const std::int64_t clip_end_sample = time_to_sample(end_ts, output_format.sample_rate);
    const std::int64_t slice_start = std::max(range.start, clip_start_sample);
    const std::int64_t slice_end = std::min(range.end(), clip_end_sample);
    if (slice_end <= slice_start) {
      continue;
    }

    const std::chrono::nanoseconds slice_start_ts =
        std::clamp(sample_to_time(slice_start, output_format.sample_rate), start_ts, end_ts);
    const std::chrono::nanoseconds slice_end_ts =
        std::clamp(sample_to_time(slice_end, output_format.sample_rate), start_ts, end_ts);

    AudioClipRequest req;
    req.track = clip.track;
    req.clip_id = clip.id;
    req.source = clip.source;
    req.output_offset = slice_start - range.start;
    req.output_frames = slice_end - slice_start;
    req.source_start = warp(clip, slice_start_ts);
    req.source_end = warp(clip, slice_end_ts);
    req.clip_source_in = clip.source_in;
    req.clip_source_out = clip.source_out;
    req.clip_timeline_start = start_ts;
    req.clip_timeline_end = end_ts;
    req.slice_timeline_start = slice_start_ts;
    req.fade_in = clip.fade_in;
    req.fade_out = clip.fade_out;
    req.clip_speed = clip.speed;
    req.effective_speed = clip.speed * effective_transport;
    req.reversed = clip.reversed;
    req.gain = clip.volume;
    requests.push_back(req);
  }
  return requests;
}

}  // namespace mediaflow::core
