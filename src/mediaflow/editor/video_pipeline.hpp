// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 视频渲染与输出直通管线（RenderPlan + FrameGraphExecutor + ClipSessionManager + FrameSink）：
//
// execute(token) 直接串联三步：
//   1. CachedRenderPlanBuilder::build(spec, token.timeline_ts) 声明式生成本帧纯数据微 DAG；
//   2. core::execute_render_plan(plan, token, *evaluator_, fg_exec, metrics) 拉模式协程求值
//      （支持多 Outlet、1-to-N 扇出零重算、2/3/4 输入交叠转场、调节层、跨轨遮罩与复合片段嵌套）；
//   3. PreviewSink / ExportSink::consume(token, frame) 受 run_on 治理直通上屏或导出。
//
// 重型解码资源（MediaStreamReader / ClipDemuxer / ClipDecoder）统一由 5 态 ClipSessionManager
// 按 ClipId 懒激活、窗口预热与冷却回收，不重叠轨道零闲置资源。

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/export_sink.hpp"
#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/preview_sink.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/epoch_barrier.hpp"
#include "mediaflow/editor/render_graph_evaluator.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/pipeline/clip_session_manager.hpp"

namespace mediaflow::editor {

class VideoSurface;

struct VideoCompileResult {
  core::Status status;
  std::vector<core::TrackId> tracks;
  std::size_t created_tracks = 0;
  std::size_t reused_tracks = 0;
  std::size_t removed_tracks = 0;

  bool ok() const noexcept { return status.ok(); }
};

class VideoPipeline final : public EpochParticipant {
 public:
  VideoPipeline(EditorRuntime& runtime, hal::IRenderer& renderer,
                core::IFramePresenter* preview_presenter = nullptr);
  VideoPipeline(EditorRuntime& runtime, VideoSurface& surface);
  ~VideoPipeline() override;

  VideoPipeline(const VideoPipeline&) = delete;
  VideoPipeline& operator=(const VideoPipeline&) = delete;

  // 更新时间线与素材表并校验源可用性；末端 Sink 与热 ClipSession 均跨 compile 保留复用。
  VideoCompileResult compile(const PlayerContent& content);

  // 执行单帧：RenderPlan -> FrameGraphExecutor -> PreviewSink/ExportSink::consume。
  core::Task<core::VideoResult> execute(const core::VideoToken& token);

  // 末端 Sink 原位热替换（不销毁任何热 ClipSession 与 RenderGraphEvaluator）。
  core::Status attach_preview_sink(core::IFramePresenter& presenter);
  core::Status attach_export_sink(
      core::IFrameCommitter& committer,
      core::ExportSink::TransparentFrameFactory transparent_frame = {});
  void detach_sink() noexcept;

  // 控制面停止请求后调用：先停 Sink、再排空关闭所有 ClipSession，可重复调用。
  void shutdown() noexcept;

  // 主动打断全链路在途阻塞读与预读等待（可跨线程调用）。
  void abort_in_flight(bool permanent = false) noexcept;

  core::PreviewSink* sink() const noexcept { return sink_.get(); }
  core::ExportSink* export_sink() const noexcept { return export_sink_.get(); }
  std::size_t track_count() const noexcept { return active_tracks_.size(); }
  std::uint64_t total_reader_seeks() const noexcept;
  std::uint64_t total_decoder_flushes() const noexcept;

  // 显式预热入口：由宿主按需调用（如 play() 前调用避免首帧冷开）；
  // wait_ready=true 时等待后台 mf-prewarm 线程完成该次预热后返回，false 时异步投递立即返回。
  core::Status prepare(std::chrono::nanoseconds playhead, int direction = 1,
                       bool wait_ready = true);

  // Dry-Run 前瞻预热：由播放/慢拖节拍驱动，按当前 playhead 与方向提前把未来片段推入预热窗口。
  // include_now_clips=true 时同时异步预热 playhead 当前帧的冷片段。
  void prewarm_ahead(std::chrono::nanoseconds playhead, int direction = 1,
                     bool keyframe_scrub_mode = false, bool include_now_clips = false);

  pipeline::ClipSessionStats session_stats() const noexcept;
  pipeline::ClipSessionState session_state(core::ClipId clip_id) const noexcept;

  // ---- EpochParticipant -----------------------------------------------
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  void resume(std::uint64_t epoch) override;

  void set_scrub_hint(core::ScrubHint hint) noexcept { scrub_hint_ = hint; }

  core::Status position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                bool force_reposition = false);

 private:
  struct PrewarmJob {
    core::Timeline timeline;
    std::uint32_t canvas_width = 0;
    std::uint32_t canvas_height = 0;
    std::uint64_t spec_version = 0;
    std::chrono::nanoseconds playhead{0};
    int direction = 1;
    bool keyframe_scrub_mode = false;
    bool include_now_clips = false;
    std::uint64_t seq = 0;
  };

  void start_prewarm_worker_locked();
  void stop_prewarm_worker() noexcept;
  void prewarm_worker_loop();
  void rebuild_sink(
      core::ExportSink::TransparentFrameFactory export_transparent_factory = {});
  void sync_sink_metrics() noexcept;
  core::RenderPlan build_plan_for_token(const core::VideoToken& token);

  EditorRuntime& runtime_;
  hal::IRenderer& renderer_;
  core::IFramePresenter* preview_presenter_ = nullptr;
  core::IFrameCommitter* export_committer_ = nullptr;

  std::unique_ptr<RenderGraphEvaluator> evaluator_;

  mutable std::mutex plan_mutex_;
  PlayerContent content_snapshot_;
  core::Timeline video_timeline_;
  std::vector<core::TrackId> active_tracks_;
  std::uint64_t spec_version_ = 0;
  core::CachedRenderPlanBuilder plan_builder_;

  std::mutex prewarm_mutex_;
  std::condition_variable prewarm_cv_;
  std::condition_variable prewarm_done_cv_;
  std::optional<PrewarmJob> pending_prewarm_;
  bool prewarm_stopping_ = false;
  bool prewarm_has_last_ = false;
  std::uint64_t prewarm_enqueued_seq_ = 0;
  std::uint64_t prewarm_completed_seq_ = 0;
  std::chrono::nanoseconds last_enqueued_playhead_{0};
  int last_enqueued_direction_ = 1;
  bool last_enqueued_keyframe_mode_ = false;
  std::uint64_t last_enqueued_spec_version_ = 0;
  std::thread prewarm_thread_;

  std::unique_ptr<core::PreviewSink> sink_;
  std::unique_ptr<core::ExportSink> export_sink_;
  core::ScrubHint scrub_hint_{};
  bool sink_initialized_ = false;
};

}  // namespace mediaflow::editor
