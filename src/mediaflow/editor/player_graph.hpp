// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Player 会话的图组合根：同时协调 VideoFlow 与可选的 AudioFlow，
// 两者各持独立的容器读取器并注册到同一个 FlowEpochBarrier 保证代次原子刷新。

#include <memory>

#include "mediaflow/editor/audio_flow.hpp"
#include "mediaflow/editor/epoch_barrier.hpp"
#include "mediaflow/editor/video_flow.hpp"

namespace mediaflow::editor {

class PlayerGraph {
 public:
  PlayerGraph(EditorRuntime& runtime, hal::IRenderer& renderer,
              core::IFramePresenter* preview_presenter = nullptr, bool enable_audio = false,
              AudioFlowConfig audio_config = {},
              std::shared_ptr<hal::IRenderer> renderer_owner = {});
  PlayerGraph(EditorRuntime& runtime, VideoSurface& surface, bool enable_audio = false,
              AudioFlowConfig audio_config = {});
  ~PlayerGraph();

  PlayerGraph(const PlayerGraph&) = delete;
  PlayerGraph& operator=(const PlayerGraph&) = delete;

  core::VideoFlowUpdateResult compile(const PlayerContent& content);
  void abort_in_flight(bool permanent = false) noexcept;
  void shutdown() noexcept;

  VideoFlow& video() noexcept { return video_; }
  const VideoFlow& video() const noexcept { return video_; }

  AudioFlow* audio() noexcept { return audio_.get(); }
  const AudioFlow* audio() const noexcept { return audio_.get(); }

  // Transport 的每次代次突变都由播放器驱动它完成一次固定阶段编排。
  FlowEpochBarrier& barrier() noexcept { return barrier_; }

 private:
  // 声明在 video_ 之前，保证超时转交后台回收时渲染代理晚于 VideoFlow 析构。
  std::shared_ptr<hal::IRenderer> renderer_owner_;
  FlowEpochBarrier barrier_;
  VideoFlow video_;
  std::unique_ptr<AudioFlow> audio_;
};

}  // namespace mediaflow::editor
