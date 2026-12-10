// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 多轨音频混音阶段：并行拉取各音频轨道链，按 planar float32 累加混音并防削波。
// 空白区间或静音轨道仍输出等长静音，保证实时播放与离线导出输出长度严格一致。

#include <cstddef>
#include <string_view>
#include <vector>

#include "mediaflow/core/runtime/audio_stage.hpp"

namespace mediaflow::core {

class AudioMixStage final : public AudioStage {
 public:
  AudioMixStage(std::string_view name, Executor& executor, std::vector<TrackId> tracks);

  std::size_t mixed_blocks() const noexcept { return mixed_blocks_; }

 protected:
  Task<AudioResult> on_execute(const AudioRequest& request) override;

 private:
  std::vector<TrackId> tracks_;
  std::size_t mixed_blocks_ = 0;
};

}  // namespace mediaflow::core
