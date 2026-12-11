// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/video_flow.hpp"

#include <algorithm>
#include <filesystem>
#include <utility>

#include "mediaflow/editor/surface.hpp"

namespace mediaflow::editor {
namespace {

std::vector<core::TrackId> collect_video_tracks(const core::Timeline& video_timeline) {
  std::vector<core::TrackId> tracks;
  tracks.reserve(video_timeline.clips().size());
  for (const core::Clip& clip : video_timeline.clips()) {
    if (!clip.offline) {
      tracks.push_back(clip.track);
    }
  }
  std::sort(tracks.begin(), tracks.end());
  tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
  return tracks;
}

}  // namespace

VideoFlow::VideoFlow(EditorRuntime& runtime, hal::IRenderer& renderer,
                     core::IFramePresenter* preview_presenter)
    : runtime_(runtime),
      renderer_(renderer),
      preview_presenter_(preview_presenter) {
  RenderGraphConfig cfg;
  cfg.session_config.soft_max_decoders = runtime_.decode_session_soft_limit;
  cfg.prefer_gpu_native_output = (preview_presenter_ != nullptr);
  evaluator_ = std::make_unique<RenderGraphEvaluator>(runtime_, renderer_, cfg);
}

VideoFlow::VideoFlow(EditorRuntime& runtime, VideoSurface& surface)
    : VideoFlow(runtime, surface.renderer(), &surface) {}

VideoFlow::~VideoFlow() { shutdown(); }

void VideoFlow::rebuild_sink(
    core::ExportSinkStage::TransparentFrameFactory export_transparent_factory) {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  if (export_sink_ != nullptr) {
    export_sink_->abort();
  }
  sink_.reset();
  export_sink_.reset();

  if (preview_presenter_ != nullptr) {
    sink_ = std::make_unique<core::PreviewSinkStage>(
        "editor.sink", runtime_.present, *preview_presenter_, core::PreviewSinkStage::NowFn{},
        &runtime_.present_timer);
  } else if (export_committer_ != nullptr) {
    export_sink_ = std::make_unique<core::ExportSinkStage>(
        "editor.export_sink", runtime_.present, *export_committer_, core::TokenId{0},
        std::chrono::nanoseconds::zero(), false, std::move(export_transparent_factory));
  }
  sync_sink_metrics();
  sink_initialized_ = true;
}

void VideoFlow::sync_sink_metrics() noexcept {
  if (sink_ != nullptr) {
    sink_->set_metrics(runtime_.metrics);
  }
  if (export_sink_ != nullptr) {
    export_sink_->set_metrics(runtime_.metrics);
  }
}

core::RenderPlan VideoFlow::build_plan_for_token(const core::VideoToken& token) {
  const core::EffectParamsVersion::Snapshot params_snap = runtime_.params.acquire();
  std::lock_guard<std::mutex> lock(plan_mutex_);
  core::SequenceSpec spec;
  spec.timeline = &video_timeline_;
  spec.canvas_width = content_snapshot_.canvas_width;
  spec.canvas_height = content_snapshot_.canvas_height;
  spec.version = spec_version_;
  spec.effect_params = params_snap.get();
  return plan_builder_.build(spec, token.timeline_ts);
}

core::Task<core::VideoResult> VideoFlow::execute(const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::VideoResult::cancelled();
  }
  if (evaluator_ == nullptr) {
    co_return core::VideoResult::failed(core::StageError::execution_failed);
  }

  const core::RenderPlan plan = build_plan_for_token(token);
  core::Executor& fg_exec =
      (renderer_.color_processor() != nullptr && preview_presenter_ != nullptr)
          ? static_cast<core::Executor&>(renderer_.context().executor())
          : static_cast<core::Executor&>(runtime_.render);

  core::VideoResult frame =
      co_await core::execute_render_plan(plan, token, *evaluator_, fg_exec, runtime_.metrics);

  if (sink_ != nullptr) {
    co_return co_await sink_->consume(token, std::move(frame));
  }
  if (export_sink_ != nullptr) {
    co_return co_await export_sink_->consume(token, std::move(frame));
  }
  co_return frame;
}

core::VideoFlowUpdateResult VideoFlow::compile(const PlayerContent& content) {
  core::VideoFlowUpdateResult result;
  const core::Timeline next_video_timeline = content.video_timeline();
  const std::vector<core::TrackId> next_tracks = collect_video_tracks(next_video_timeline);
  result.tracks = next_tracks;

  // 轻量源可用性校验（不提前打开任何解码器与文件句柄，保持不重叠轨零资源占用）。
  for (const core::Clip& clip : next_video_timeline.clips()) {
    if (clip.offline) {
      continue;
    }
    const auto it = content.sources.find(clip.source);
    if (it == content.sources.end() || it->second.path.empty() ||
        !std::filesystem::exists(std::filesystem::path(it->second.path))) {
      result.error = core::FlowError::unknown_stage;
      return result;
    }
  }

  // 统计复用 / 新增 / 移除轨道数（保持与既有 VideoFlowUpdateResult 语义兼容）。
  for (core::TrackId t : active_tracks_) {
    if (!std::binary_search(next_tracks.begin(), next_tracks.end(), t)) {
      ++result.removed_tracks;
    }
  }
  for (core::TrackId t : next_tracks) {
    if (std::binary_search(active_tracks_.begin(), active_tracks_.end(), t)) {
      ++result.reused_tracks;
    } else {
      ++result.created_tracks;
    }
  }

  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    content_snapshot_ = content;
    video_timeline_ = next_video_timeline;
    active_tracks_ = next_tracks;
    ++spec_version_;
    plan_builder_.invalidate();
  }

  if (evaluator_ != nullptr) {
    evaluator_->set_sources(content.sources);
    evaluator_->set_prefer_gpu_native_output(preview_presenter_ != nullptr);
    if (result.removed_tracks > 0) {
      evaluator_->clear_idle();
    }
  }

  if (!sink_initialized_) {
    rebuild_sink();
  } else {
    sync_sink_metrics();
  }

  result.compositor = nullptr;
  result.sink = sink_ != nullptr ? static_cast<core::VideoStage*>(sink_.get())
                                 : static_cast<core::VideoStage*>(export_sink_.get());
  return result;
}

core::Status VideoFlow::attach_preview_sink(core::IFramePresenter& presenter) {
  preview_presenter_ = &presenter;
  export_committer_ = nullptr;
  if (evaluator_ != nullptr) {
    evaluator_->set_prefer_gpu_native_output(true);
  }
  rebuild_sink();
  return {};
}

core::Status VideoFlow::attach_export_sink(
    core::IFrameCommitter& committer,
    core::ExportSinkStage::TransparentFrameFactory transparent_frame) {
  preview_presenter_ = nullptr;
  export_committer_ = &committer;
  if (evaluator_ != nullptr) {
    evaluator_->set_prefer_gpu_native_output(false);
  }
  rebuild_sink(std::move(transparent_frame));
  return {};
}

void VideoFlow::detach_sink() noexcept {
  preview_presenter_ = nullptr;
  export_committer_ = nullptr;
  if (evaluator_ != nullptr) {
    evaluator_->set_prefer_gpu_native_output(false);
  }
  if (sink_initialized_) {
    rebuild_sink();
  }
}

void VideoFlow::abort_in_flight(bool permanent) noexcept {
  if (permanent && sink_ != nullptr) {
    sink_->abort();
  }
  if (permanent && export_sink_ != nullptr) {
    export_sink_->abort();
  }
  if (evaluator_ != nullptr) {
    evaluator_->abort_in_flight(permanent);
  }
}

void VideoFlow::shutdown() noexcept {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  if (export_sink_ != nullptr) {
    export_sink_->abort();
  }
  sink_.reset();
  export_sink_.reset();
  preview_presenter_ = nullptr;
  export_committer_ = nullptr;
  sink_initialized_ = false;
  if (evaluator_ != nullptr) {
    evaluator_->shutdown();
  }
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    active_tracks_.clear();
  }
}

std::uint64_t VideoFlow::total_reader_seeks() const noexcept {
  return evaluator_ != nullptr ? evaluator_->total_reader_seeks() : 0;
}

std::uint64_t VideoFlow::total_decoder_flushes() const noexcept {
  return evaluator_ != nullptr ? evaluator_->total_decoder_flushes() : 0;
}

void VideoFlow::prewarm_ahead(std::chrono::nanoseconds playhead, int direction,
                              bool keyframe_scrub_mode) {
  if (evaluator_ == nullptr) {
    return;
  }
  core::Timeline tl_copy;
  std::uint32_t w = 0;
  std::uint32_t h = 0;
  std::uint64_t ver = 0;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    tl_copy = video_timeline_;
    w = content_snapshot_.canvas_width;
    h = content_snapshot_.canvas_height;
    ver = spec_version_;
  }
  core::SequenceSpec spec;
  spec.timeline = &tl_copy;
  spec.canvas_width = w;
  spec.canvas_height = h;
  spec.version = ver;
  evaluator_->prewarm_dry_run(spec, playhead, direction, keyframe_scrub_mode);
}

pipeline::ClipSessionStats VideoFlow::session_stats() const noexcept {
  return evaluator_ != nullptr ? evaluator_->session_stats() : pipeline::ClipSessionStats{};
}

pipeline::ClipSessionState VideoFlow::session_state(core::ClipId clip_id) const noexcept {
  return evaluator_ != nullptr ? evaluator_->session_state(clip_id)
                               : pipeline::ClipSessionState::cold;
}

void VideoFlow::quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) {
  if (evaluator_ != nullptr) {
    evaluator_->quiesce(epoch, target);
  }
}

core::Status VideoFlow::reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) {
  if (evaluator_ == nullptr) {
    return {};
  }
  PlayerContent snap;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    snap = content_snapshot_;
  }
  return evaluator_->reset_local(snap, epoch, target);
}

void VideoFlow::resume(std::uint64_t epoch) {
  if (evaluator_ != nullptr) {
    evaluator_->resume(epoch);
  }
}

core::Status VideoFlow::position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                         bool force_reposition) {
  const core::ScrubHint active_hint = std::exchange(scrub_hint_, core::ScrubHint{});
  if (evaluator_ == nullptr) {
    return {};
  }
  PlayerContent snap;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    snap = content_snapshot_;
  }
  return evaluator_->position_sources(snap, epoch, target, active_hint, force_reposition);
}

}  // namespace mediaflow::editor
