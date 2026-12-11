// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/video_flow.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <utility>

#include "mediaflow/core/executor/thread_name.hpp"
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
    evaluator_->set_track_count(next_tracks.size());
    evaluator_->set_prefer_gpu_native_output(preview_presenter_ != nullptr);
    if (result.removed_tracks > 0) {
      evaluator_->clear_idle();
    }
  }

  {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    prewarm_stopping_ = false;
    prewarm_has_last_ = false;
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
  if (permanent) {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    pending_prewarm_.reset();
  }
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
  stop_prewarm_worker();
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

void VideoFlow::start_prewarm_worker_locked() {
  if (prewarm_thread_.joinable()) {
    return;
  }
  prewarm_stopping_ = false;
  prewarm_thread_ = std::thread([this]() { prewarm_worker_loop(); });
}

void VideoFlow::stop_prewarm_worker() noexcept {
  std::thread worker;
  {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    prewarm_stopping_ = true;
    pending_prewarm_.reset();
    prewarm_has_last_ = false;
    worker = std::move(prewarm_thread_);
  }
  prewarm_cv_.notify_all();
  prewarm_done_cv_.notify_all();
  if (worker.joinable()) {
    worker.join();
  }
}

void VideoFlow::prewarm_worker_loop() {
  core::detail::set_current_thread_name("mf-prewarm");
  for (;;) {
    std::optional<PrewarmJob> job;
    bool timed_out = false;
    {
      std::unique_lock<std::mutex> lock(prewarm_mutex_);
      const bool has_cooldown =
          evaluator_ != nullptr && evaluator_->session_stats().cooldown_decoders > 0;
      if (has_cooldown) {
        timed_out = !prewarm_cv_.wait_for(
            lock, std::chrono::milliseconds(500),
            [this]() { return prewarm_stopping_ || pending_prewarm_.has_value(); });
      } else {
        prewarm_cv_.wait(lock, [this]() { return prewarm_stopping_ || pending_prewarm_.has_value(); });
      }
      if (prewarm_stopping_) {
        return;
      }
      if (pending_prewarm_.has_value()) {
        job = std::move(pending_prewarm_);
        pending_prewarm_.reset();
      }
    }
    if (evaluator_ == nullptr) {
      continue;
    }
    if (!job.has_value()) {
      if (timed_out) {
        static_cast<void>(evaluator_->gc_expired());
      }
      continue;
    }
    core::SequenceSpec spec;
    spec.timeline = &job->timeline;
    spec.canvas_width = job->canvas_width;
    spec.canvas_height = job->canvas_height;
    spec.version = job->spec_version;
    evaluator_->prewarm_dry_run(spec, job->playhead, job->direction, job->keyframe_scrub_mode,
                                job->include_now_clips);
    if (job->seq > 0) {
      {
        std::lock_guard<std::mutex> lock(prewarm_mutex_);
        if (job->seq > prewarm_completed_seq_) {
          prewarm_completed_seq_ = job->seq;
        }
      }
      prewarm_done_cv_.notify_all();
    }
  }
}

core::Status VideoFlow::prepare(std::chrono::nanoseconds playhead, int direction, bool wait_ready) {
  if (evaluator_ == nullptr) {
    return core::ErrorCode::not_ready;
  }
  const int dir = direction < 0 ? -1 : 1;

  PrewarmJob job;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    if (active_tracks_.empty()) {
      return {};
    }
    job.timeline = video_timeline_;
    job.canvas_width = content_snapshot_.canvas_width;
    job.canvas_height = content_snapshot_.canvas_height;
    job.spec_version = spec_version_;
  }
  job.playhead = playhead;
  job.direction = dir;
  job.keyframe_scrub_mode = false;
  job.include_now_clips = true;

  std::uint64_t target_seq = 0;
  {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    if (prewarm_stopping_) {
      return core::ErrorCode::cancelled;
    }
    start_prewarm_worker_locked();
    target_seq = ++prewarm_enqueued_seq_;
    job.seq = target_seq;
    last_enqueued_playhead_ = playhead;
    last_enqueued_direction_ = dir;
    last_enqueued_keyframe_mode_ = false;
    last_enqueued_spec_version_ = job.spec_version;
    prewarm_has_last_ = true;
    pending_prewarm_ = std::move(job);
  }
  prewarm_cv_.notify_one();

  if (!wait_ready) {
    return {};
  }

  std::unique_lock<std::mutex> lock(prewarm_mutex_);
  prewarm_done_cv_.wait(lock, [this, target_seq]() {
    return prewarm_stopping_ || prewarm_completed_seq_ >= target_seq;
  });
  return prewarm_stopping_ ? core::ErrorCode::cancelled : core::Status{};
}

void VideoFlow::prewarm_ahead(std::chrono::nanoseconds playhead, int direction,
                              bool keyframe_scrub_mode, bool include_now_clips) {
  if (evaluator_ == nullptr) {
    return;
  }
  const int dir = direction < 0 ? -1 : 1;

  // 轻量节流 + 最新值合并：同方向同版本同模式下播放头推进不足 80ms 时跳过重复投递，
  // 避免 30fps 主泵线程每帧拷贝 Timeline；真正打开/探测全部在独立 mf-prewarm 线程异步完成。
  constexpr std::chrono::nanoseconds kPrewarmEnqueueStep = std::chrono::milliseconds(80);
  std::uint64_t current_ver = 0;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    current_ver = spec_version_;
  }
  if (!include_now_clips) {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    if (prewarm_has_last_ && last_enqueued_spec_version_ == current_ver &&
        last_enqueued_direction_ == dir && last_enqueued_keyframe_mode_ == keyframe_scrub_mode &&
        std::llabs((playhead - last_enqueued_playhead_).count()) < kPrewarmEnqueueStep.count()) {
      return;
    }
  }

  PrewarmJob job;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    job.timeline = video_timeline_;
    job.canvas_width = content_snapshot_.canvas_width;
    job.canvas_height = content_snapshot_.canvas_height;
    job.spec_version = spec_version_;
  }
  job.playhead = playhead;
  job.direction = dir;
  job.keyframe_scrub_mode = keyframe_scrub_mode;
  job.include_now_clips = include_now_clips;

  {
    std::lock_guard<std::mutex> lock(prewarm_mutex_);
    if (prewarm_stopping_) {
      return;
    }
    start_prewarm_worker_locked();
    last_enqueued_playhead_ = playhead;
    last_enqueued_direction_ = dir;
    last_enqueued_keyframe_mode_ = keyframe_scrub_mode;
    last_enqueued_spec_version_ = job.spec_version;
    prewarm_has_last_ = true;
    pending_prewarm_ = std::move(job);
  }
  prewarm_cv_.notify_one();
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
