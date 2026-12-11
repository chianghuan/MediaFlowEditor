// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/player_graph.hpp"

#include "mediaflow/editor/surface.hpp"

namespace mediaflow::editor {

PlayerGraph::PlayerGraph(EditorRuntime& runtime, hal::IRenderer& renderer,
                         core::IFramePresenter* preview_presenter, bool enable_audio,
                         AudioPipelineConfig audio_config,
                         std::shared_ptr<hal::IRenderer> renderer_owner)
    : renderer_owner_(std::move(renderer_owner)),
      video_(runtime, renderer, preview_presenter),
      audio_(enable_audio ? std::make_unique<AudioPipeline>(runtime, audio_config) : nullptr) {
  barrier_.add_participant(&video_);
  if (audio_ != nullptr) {
    barrier_.add_participant(audio_.get());
  }
  barrier_.set_source_positioner(
      [this](std::uint64_t epoch, std::chrono::nanoseconds target) -> core::Status {
        if (const core::Status v = video_.position_sources(epoch, target); !v.ok()) {
          return v;
        }
        if (audio_ != nullptr) {
          if (const core::Status a = audio_->position_sources(epoch, target); !a.ok()) {
            return a;
          }
        }
        return {};
      });
}

PlayerGraph::PlayerGraph(EditorRuntime& runtime, VideoSurface& surface, bool enable_audio,
                         AudioPipelineConfig audio_config)
    : PlayerGraph(runtime, surface.renderer(), &surface, enable_audio, audio_config) {}

PlayerGraph::~PlayerGraph() { shutdown(); }

void PlayerGraph::abort_in_flight(bool permanent) noexcept {
  video_.abort_in_flight(permanent);
  if (audio_ != nullptr) {
    audio_->abort_in_flight();
  }
}

void PlayerGraph::shutdown() noexcept {
  if (audio_ != nullptr) {
    audio_->shutdown();
  }
  video_.shutdown();
}

VideoCompileResult PlayerGraph::compile(const PlayerContent& content) {
  VideoCompileResult video_result = video_.compile(content);
  if (!video_result.ok()) {
    return video_result;
  }
  if (audio_ != nullptr) {
    const AudioCompileResult audio_result = audio_->compile(content);
    if (!audio_result.ok()) {
      video_result.status = core::ErrorCode::invalid_argument;
    }
  }
  return video_result;
}

}  // namespace mediaflow::editor
