// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/render_graph_evaluator.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "mediaflow/editor/clip_decode_session.hpp"
#include "mediaflow/editor/ops/ops.hpp"

namespace mediaflow::editor {
namespace {

bool trace_prewarm_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MEDIAFLOW_TRACE_PREWARM");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 按 variant 实际类型分发到对应算子实现；新增 op 时遗漏重载会在此编译失败。
struct OpDispatcher {
  OpContext& ctx;
  std::span<const core::EvaluatedInput> inputs;
  const core::VideoToken& token;

  core::Task<core::NodeOutputs> operator()(const core::ClipDecodeOp& op) const {
    return eval_clip_decode(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ImageLoadOp& op) const {
    return eval_image_load(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::ColorNormalizeOp& op) const {
    return eval_color_normalize(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::EffectOp& op) const {
    return eval_effect(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::TransitionOp& op) const {
    return eval_transition(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::MaskApplyOp& op) const {
    return eval_mask_apply(ctx, op, inputs, token);
  }
  core::Task<core::NodeOutputs> operator()(const core::CompositorOp& op) const {
    return eval_compositor(ctx, op, inputs, token);
  }
};

}  // namespace

struct RenderGraphEvaluator::Impl {
  Impl(EditorRuntime& rt, hal::IRenderer& rend, RenderGraphConfig cfg)
      : ctx(rt, rend, cfg.session_config), config(cfg) {
    ctx.prefer_gpu_native_output = cfg.prefer_gpu_native_output;
  }

  OpContext ctx;
  RenderGraphConfig config;
};

RenderGraphEvaluator::RenderGraphEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                                           RenderGraphConfig config)
    : impl_(std::make_unique<Impl>(runtime, renderer, config)) {}

RenderGraphEvaluator::~RenderGraphEvaluator() = default;

void RenderGraphEvaluator::set_sources(std::unordered_map<core::SourceId, SourceEntry> sources) {
  std::lock_guard<std::mutex> lock(impl_->ctx.sources_mutex);
  impl_->ctx.sources = std::move(sources);
}

void RenderGraphEvaluator::set_track_count(std::size_t track_count) noexcept {
  // 纯闲置 cooldown 槽数与有效视频轨道数按比例挂钩（约 0.5x，夹在 [1, soft_max / 3]）：
  // 当前帧活跃片段受 active_now_clips 保护不计入闲置槽，避免多段切点/Scrub 堆积过多冗余解码器。
  const std::size_t soft_cap =
      std::max<std::size_t>(1U, impl_->config.session_config.soft_max_decoders / 3U);
  const std::size_t proportional = (track_count + 1U) / 2U;
  const std::size_t idle_limit = std::clamp<std::size_t>(proportional, 1U, soft_cap);
  impl_->ctx.sessions().set_max_idle_cooldown_sessions(idle_limit);
}

void RenderGraphEvaluator::set_prefer_gpu_native_output(bool prefer_native) noexcept {
  impl_->config.prefer_gpu_native_output = prefer_native;
  impl_->ctx.prefer_gpu_native_output = prefer_native;
}

core::Executor& RenderGraphEvaluator::executor_for(const core::RenderNode& node) noexcept {
  if (const auto* dec = std::get_if<core::ClipDecodeOp>(&node.op)) {
    return impl_->ctx.clip_decode_exec(dec->clip_id);
  }
  return impl_->ctx.gpu_or_render_exec();
}

core::Task<core::NodeOutputs> RenderGraphEvaluator::evaluate(
    const core::RenderNode& node, const std::vector<core::EvaluatedInput>& inputs,
    const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }
  co_return co_await std::visit(OpDispatcher{impl_->ctx, inputs, token}, node.op);
}

void RenderGraphEvaluator::prewarm_dry_run(const core::SequenceSpec& spec,
                                           core::Timestamp playhead, int direction,
                                           bool keyframe_scrub_mode, bool include_now_clips) {
  const int dir = direction < 0 ? -1 : 1;
  const core::Timestamp probe_ts =
      dir > 0 ? (playhead + impl_->config.prewarm_lookahead)
              : std::max(core::Timestamp{0}, playhead - impl_->config.prewarm_lookahead);

  const core::RenderPlan now_plan = core::build_render_plan(spec, playhead);
  const core::RenderPlan future_plan = core::build_render_plan(spec, probe_ts);
  const std::vector<core::ClipDecodeOp> now_ops = core::extract_decode_targets(now_plan);
  const std::vector<core::ClipDecodeOp> future_ops = core::extract_decode_targets(future_plan);

  // 建立当前帧活跃片段集合（既保护当前帧热会话不被闲置裁剪，又用于判定同源无交叠硬切可过户复用）。
  std::vector<core::ClipId> active_now_clips;
  active_now_clips.reserve(now_ops.size());
  for (const core::ClipDecodeOp& op : now_ops) {
    active_now_clips.push_back(op.clip_id);
  }

  // 构建片段时间线区间查询表，用于精确区分「同源无交叠硬切（复用过户）」与「同源交叠/跨轨并行（必须独立预热）」。
  std::unordered_map<core::ClipId, std::pair<core::Timestamp, core::Timestamp>> clip_intervals;
  if (spec.timeline != nullptr) {
    clip_intervals.reserve(spec.timeline->clips().size());
    for (const core::Clip& c : spec.timeline->clips()) {
      clip_intervals.emplace(c.id, std::pair{c.timeline_start, core::clip_end(c)});
    }
  }
  auto intervals_overlap = [&](core::ClipId a, core::ClipId b) noexcept -> bool {
    const auto ia = clip_intervals.find(a);
    const auto ib = clip_intervals.find(b);
    if (ia == clip_intervals.end() || ib == clip_intervals.end()) {
      return true;  // 未知区间时保守按交叠处理，避免漏预热。
    }
    return ia->second.first < ib->second.second && ib->second.first < ia->second.second;
  };

  std::vector<bool> donor_claimed(now_ops.size(), false);
  std::vector<pipeline::ClipPrewarmTarget> targets;
  targets.reserve(now_ops.size() + future_ops.size());

  // compile() 初始零阻塞预热模式：先把 playhead 当前帧（如 t=0）的冷片段送入预热队列，
  // 消除首帧冷启动探测延迟，同时不提前打开更远轨道的闲置解码器。
  if (include_now_clips) {
    for (const core::ClipDecodeOp& dec : now_ops) {
      pipeline::ClipPrewarmTarget t;
      t.clip_id = dec.clip_id;
      t.source_id = dec.source_id;
      t.boundary = playhead;
      t.is_overlap_transition = dec.is_overlap_transition;
      targets.push_back(t);
    }
  }

  for (const core::ClipDecodeOp& dec : future_ops) {
    if (std::find(active_now_clips.begin(), active_now_clips.end(), dec.clip_id) !=
        active_now_clips.end()) {
      continue;
    }

    // 同源无交叠硬切复用优化：若当前活跃集合中存在同 SourceId 且时间区间严格不交叠的片段 A，
    // 切点到达时 ClipSessionManager::acquire_active 会零重开原位过户 A 的热解码器给 dec，
    // 无需提前为 dec 多开一份冗余 L1 解码器（显著削减多段剪辑的峰值内存）。
    bool covered_by_same_source_handoff = false;
    if (!dec.is_overlap_transition) {
      for (std::size_t i = 0; i < now_ops.size(); ++i) {
        if (donor_claimed[i]) {
          continue;
        }
        const core::ClipDecodeOp& active_op = now_ops[i];
        if (active_op.source_id == dec.source_id && active_op.clip_id != dec.clip_id &&
            !intervals_overlap(active_op.clip_id, dec.clip_id)) {
          donor_claimed[i] = true;
          covered_by_same_source_handoff = true;
          break;
        }
      }
    }
    if (covered_by_same_source_handoff) {
      continue;
    }

    pipeline::ClipPrewarmTarget t;
    t.clip_id = dec.clip_id;
    t.source_id = dec.source_id;
    t.boundary = probe_ts;
    t.is_overlap_transition = dec.is_overlap_transition;
    targets.push_back(t);
  }

  pipeline::ClipSessionManager& sessions = impl_->ctx.sessions();
  const auto before_stats = sessions.stats();
  sessions.sync_window(pipeline::ClipSessionManager::WallClock::now(), playhead, dir, targets,
                       keyframe_scrub_mode, active_now_clips);
  if (trace_prewarm_enabled()) {
    const auto after_stats = sessions.stats();
    if (after_stats.warm_l1_decoders != before_stats.warm_l1_decoders ||
        after_stats.warm_l0_containers != before_stats.warm_l0_containers ||
        after_stats.evictions != before_stats.evictions) {
      std::fprintf(stderr,
                   "[renderplan-prewarm] now=%.3fs probe=%.3fs open=%zu/%zu "
                   "(active=%zu warm_l1=%zu cool=%zu l0=%zu hits=%llu handoffs=%llu)\n",
                   static_cast<double>(playhead.count()) / 1e9,
                   static_cast<double>(probe_ts.count()) / 1e9,
                   after_stats.total_open_decoders(), after_stats.soft_max_decoders,
                   after_stats.active_decoders, after_stats.warm_l1_decoders,
                   after_stats.cooldown_decoders, after_stats.warm_l0_containers,
                   static_cast<unsigned long long>(after_stats.prewarm_hits),
                   static_cast<unsigned long long>(after_stats.same_source_handoffs));
    }
  }
}

void RenderGraphEvaluator::abort_in_flight(bool permanent) noexcept {
  impl_->ctx.sessions().for_each_session(
      [permanent](core::ClipId, core::SourceId, pipeline::ClipSessionState,
                  const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->abort_in_flight(permanent);
      });
}

void RenderGraphEvaluator::quiesce(std::uint64_t /*epoch*/,
                                   std::chrono::nanoseconds /*target*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->quiesce();
      });
}

core::Status RenderGraphEvaluator::position_sources(const PlayerContent& content,
                                                    std::uint64_t epoch,
                                                    std::chrono::nanoseconds target,
                                                    const core::ScrubHint& hint,
                                                    bool force_reposition) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }

  core::Status first_err{};
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        auto* real = static_cast<RealClipDecodeSession*>(sess.get());
        const auto found = active_reqs.find(clip_id);
        if (found != active_reqs.end()) {
          const core::Status st =
              real->position_for_epoch(epoch, found->second, hint, force_reposition);
          if (!st.ok() && first_err.ok()) {
            first_err = st;
          }
        } else {
          real->set_inactive_epoch(epoch);
        }
      });
  return first_err;
}

core::Status RenderGraphEvaluator::reset_local(const PlayerContent& content, std::uint64_t epoch,
                                               std::chrono::nanoseconds target) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }
  impl_->ctx.sessions().for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        if (const auto found = active_reqs.find(clip_id); found != active_reqs.end()) {
          static_cast<RealClipDecodeSession*>(sess.get())
              ->reset_local_for_epoch(epoch, found->second.source_ts);
        }
      });
  return {};
}

void RenderGraphEvaluator::resume(std::uint64_t /*epoch*/) {
  impl_->ctx.sessions().for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->resume();
      });
}

std::uint64_t RenderGraphEvaluator::total_reader_seeks() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->reader_seeks();
      });
  return total;
}

std::uint64_t RenderGraphEvaluator::total_decoder_flushes() const noexcept {
  std::uint64_t total = 0;
  impl_->ctx.sessions().for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->decoder_flushes();
      });
  return total;
}

std::size_t RenderGraphEvaluator::gc_expired() noexcept {
  return impl_->ctx.sessions().gc_expired();
}

void RenderGraphEvaluator::clear_idle() noexcept { impl_->ctx.sessions().clear_idle(); }

void RenderGraphEvaluator::shutdown() noexcept { impl_->ctx.shutdown(); }

pipeline::ClipSessionState RenderGraphEvaluator::session_state(
    core::ClipId clip_id) const noexcept {
  return impl_->ctx.sessions().state_of(clip_id);
}

pipeline::ClipSessionStats RenderGraphEvaluator::session_stats() const noexcept {
  return impl_->ctx.sessions().stats();
}

}  // namespace mediaflow::editor
