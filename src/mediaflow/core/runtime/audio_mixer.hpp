// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 多轨音频混音器（经 core::run_on 切到混音执行器运行）：
// 并行拉取各活动音频轨，按 planar float32 累加混音、施加主增益并防削波。
// 空白区间或静音轨道仍输出等长静音，保证实时播放与离线导出输出长度严格一致。

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/audio_request.hpp"
#include "mediaflow/core/trace/metrics.hpp"

namespace mediaflow::core {

class AudioMixer final {
 public:
  using TrackPullFn = std::function<Task<AudioResult>(TrackId, const AudioRequest&)>;

  AudioMixer(std::string_view name, Executor& executor);

  AudioMixer(const AudioMixer&) = delete;
  AudioMixer& operator=(const AudioMixer&) = delete;

  std::string_view name() const noexcept { return name_; }
  Executor& executor() const noexcept { return executor_; }

  void set_metrics(Metrics* metrics) noexcept {
    metrics_.store(metrics, std::memory_order_release);
  }
  Metrics* metrics() const noexcept { return metrics_.load(std::memory_order_acquire); }

  std::size_t mixed_blocks() const noexcept { return mixed_blocks_; }

  // 经 run_on 切至 executor_，并行拉取活动轨道并累加混音。
  Task<AudioResult> mix(const AudioRequest& request, std::vector<TrackId> tracks,
                        TrackPullFn pull_track);

 private:
  Task<AudioResult> mix_on_executor(const AudioRequest& request,
                                    const std::vector<TrackId>& tracks,
                                    const TrackPullFn& pull_track);

  std::string name_;
  Executor& executor_;
  std::atomic<Metrics*> metrics_{nullptr};
  std::size_t mixed_blocks_ = 0;
};

}  // namespace mediaflow::core
