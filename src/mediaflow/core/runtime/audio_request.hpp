// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 音频图契约：AudioRequest / AudioResult 与时间线样本区间解析。
//
// 约束：
// - 复用 TokenContext（epoch / speed / cancel / clock）与 BasicStage / BasicFlow 骨架；
// - 音频图内部样本统一 planar float32（第 c 声道在偏移 c * frames）；
// - 设备回调边界与离线导出边界才转换为 interleaved float32。

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/runtime/stage_result.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::core {

struct AudioFormat {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;

  bool valid() const noexcept { return sample_rate > 0 && channel_count > 0; }

  friend bool operator==(const AudioFormat&, const AudioFormat&) noexcept = default;
};

// 时间线输出采样区间 [start, start + frames)。
struct SampleRange {
  std::int64_t start = 0;
  std::int64_t frames = 0;

  std::int64_t end() const noexcept { return start + frames; }
  bool empty() const noexcept { return frames <= 0; }

  friend bool operator==(const SampleRange&, const SampleRange&) noexcept = default;
};

// 采样序号 -> 纳秒时间戳（使用整数高精度换算，避免浮点累积漂移）。
inline std::chrono::nanoseconds sample_to_time(std::int64_t sample_index,
                                               std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0 || sample_index == 0) {
    return std::chrono::nanoseconds::zero();
  }
  const long double ns = static_cast<long double>(sample_index) * 1'000'000'000.0L /
                         static_cast<long double>(sample_rate);
  return std::chrono::nanoseconds{static_cast<std::int64_t>(std::llround(ns))};
}

// 纳秒时间戳 -> 采样序号（向下取整，对齐时间线区间边界）。
inline std::int64_t time_to_sample(std::chrono::nanoseconds time,
                                   std::uint32_t sample_rate) noexcept {
  if (sample_rate == 0) {
    return 0;
  }
  const long double samples = static_cast<long double>(time.count()) *
                              static_cast<long double>(sample_rate) / 1'000'000'000.0L;
  return static_cast<std::int64_t>(std::floor(samples));
}

// 单个音频片段在本次输出块内的活动子区间与源映射描述。
struct AudioClipRequest {
  TrackId track = 0;
  ClipId clip_id = 0;
  SourceId source = 0;
  // 本片段在当前 AudioRequest::range 内覆盖的相对偏移与帧数：
  // 写入输出块的 [output_offset, output_offset + output_frames)。
  std::int64_t output_offset = 0;
  std::int64_t output_frames = 0;
  // 本子区间起止对应的源时刻（已由 Timeline::warp 换算，倒放时 source_end < source_start）。
  std::chrono::nanoseconds source_start{0};
  std::chrono::nanoseconds source_end{0};
  // 片段完整源范围（用于边界钳制与倒放窗界定）。
  std::chrono::nanoseconds clip_source_in{0};
  std::chrono::nanoseconds clip_source_out{0};
  // 片段完整时间线范围与淡入/淡出时长（用于逐样本计算平滑包络）。
  std::chrono::nanoseconds clip_timeline_start{0};
  std::chrono::nanoseconds clip_timeline_end{0};
  std::chrono::nanoseconds slice_timeline_start{0};
  std::chrono::nanoseconds fade_in{0};
  std::chrono::nanoseconds fade_out{0};
  double clip_speed = 1.0;
  double effective_speed = 1.0;  // clip_speed * transport_speed
  bool reversed = false;
  bool muted = false;
  float gain = 1.0F;
};

// 平面 float32 音频块：第 c 声道位于 samples[c * frames .. (c + 1) * frames)。
struct AudioBlock {
  AudioFormat format{};
  std::int64_t frames = 0;
  std::vector<float> samples;

  bool valid() const noexcept {
    return format.valid() && frames >= 0 &&
           samples.size() == static_cast<std::size_t>(format.channel_count) *
                                 static_cast<std::size_t>(frames);
  }

  static AudioBlock silence(AudioFormat fmt, std::int64_t frame_count) {
    AudioBlock block;
    block.format = fmt;
    block.frames = frame_count > 0 ? frame_count : 0;
    if (fmt.valid() && block.frames > 0) {
      block.samples.assign(static_cast<std::size_t>(fmt.channel_count) *
                               static_cast<std::size_t>(block.frames),
                           0.0F);
    }
    return block;
  }

  float* channel_data(std::uint32_t channel) noexcept {
    return samples.data() +
           static_cast<std::size_t>(channel) * static_cast<std::size_t>(frames);
  }

  const float* channel_data(std::uint32_t channel) const noexcept {
    return samples.data() +
           static_cast<std::size_t>(channel) * static_cast<std::size_t>(frames);
  }
};

struct AudioRequest {
  TokenContext context;
  SampleRange range;
  AudioFormat output_format;
  std::vector<TrackId> active_tracks;
  bool clip_plan = false;
  std::vector<AudioClipRequest> clips;
  float master_gain = 1.0F;
  bool master_muted = false;

  bool cancelled() const noexcept { return context.cancelled(); }
  bool stale() const noexcept { return context.stale(); }
};

struct AudioResult {
  StageStatus status = StageStatus::ok;
  AudioBlock samples;
  SampleRange range;
  StageError error = StageError::none;

  bool ok() const noexcept { return status == StageStatus::ok; }

  static AudioResult success(AudioBlock block, SampleRange sample_range = {}) {
    return AudioResult{StageStatus::ok, std::move(block), sample_range, StageError::none};
  }

  static AudioResult missing() noexcept {
    return AudioResult{StageStatus::missing, AudioBlock{}, SampleRange{}, StageError::none};
  }

  static AudioResult no_material() noexcept {
    return AudioResult{StageStatus::no_material, AudioBlock{}, SampleRange{}, StageError::none};
  }

  static AudioResult end_of_stream() noexcept {
    return AudioResult{StageStatus::end_of_stream, AudioBlock{}, SampleRange{}, StageError::none};
  }

  static AudioResult skipped() noexcept {
    return AudioResult{StageStatus::skipped, AudioBlock{}, SampleRange{}, StageError::none};
  }

  static AudioResult cancelled() noexcept {
    return AudioResult{StageStatus::cancelled, AudioBlock{}, SampleRange{}, StageError::none};
  }

  static AudioResult failed(StageError err) noexcept {
    return AudioResult{StageStatus::failed, AudioBlock{}, SampleRange{}, err};
  }
};

// 解析音频时间线在指定输出样本区间 [range.start, range.end) 内的全部活动片段切片。
std::vector<AudioClipRequest> resolve_audio_clip_requests(const Timeline& audio_timeline,
                                                          SampleRange range,
                                                          AudioFormat output_format,
                                                          double transport_speed = 1.0);

}  // namespace mediaflow::core
