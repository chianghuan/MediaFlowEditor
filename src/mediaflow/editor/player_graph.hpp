// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Player 会话的管线组合根：同时协调 VideoPipeline 与可选的 AudioPipeline，
// 两者各持独立的容器读取器并注册到同一个 EpochBarrier 保证代次原子刷新。

#include <memory>

#include "mediaflow/editor/audio_pipeline.hpp"
#include "mediaflow/editor/epoch_barrier.hpp"
#include "mediaflow/editor/video_pipeline.hpp"

namespace mediaflow::editor {

class PlayerGraph {
 public:
  PlayerGraph(EditorRuntime& runtime, hal::IRenderer& renderer,
              core::IFramePresenter* preview_presenter = nullptr, bool enable_audio = false,
              AudioPipelineConfig audio_config = {},
              std::shared_ptr<hal::IRenderer> renderer_owner = {});
  PlayerGraph(EditorRuntime& runtime, VideoSurface& surface, bool enable_audio = false,
              AudioPipelineConfig audio_config = {});
  ~PlayerGraph();

  PlayerGraph(const PlayerGraph&) = delete;
  PlayerGraph& operator=(const PlayerGraph&) = delete;

  VideoCompileResult compile(const PlayerContent& content);
  void abort_in_flight(bool permanent = false) noexcept;
  void shutdown() noexcept;

  VideoPipeline& video() noexcept { return video_; }
  const VideoPipeline& video() const noexcept { return video_; }

  AudioPipeline* audio() noexcept { return audio_.get(); }
  const AudioPipeline* audio() const noexcept { return audio_.get(); }

  // Transport 的每次代次突变都由播放器驱动它完成一次固定阶段编排。
  EpochBarrier& barrier() noexcept { return barrier_; }

 private:
  // 声明在 video_ 之前，保证超时转交后台回收时渲染代理晚于 VideoPipeline 析构。
  std::shared_ptr<hal::IRenderer> renderer_owner_;
  EpochBarrier barrier_;
  VideoPipeline video_;
  std::unique_ptr<AudioPipeline> audio_;
};

}  // namespace mediaflow::editor
