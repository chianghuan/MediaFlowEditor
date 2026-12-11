// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/core/runtime/render_plan.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <utility>

namespace mediaflow::core {
namespace {

class PlanCompiler {
 public:
  explicit PlanCompiler(const SequenceSpec& root_spec) : root_spec_(root_spec) {}

  RenderPlan compile(Timestamp pts) {
    plan_.timeline_ts = pts;
    compute_valid_interval(root_spec_, pts);
    const std::optional<PortRef> root = compile_sequence(root_spec_, pts);
    if (root.has_value()) {
      plan_.root = root->node;
    } else {
      plan_.root = kInvalidNodeId;
    }
    return std::move(plan_);
  }

 private:
  NodeId add_node(std::vector<PortRef> inputs, RenderOp op, PortIndex output_count = 1) {
    const NodeId id = static_cast<NodeId>(plan_.nodes.size());
    RenderNode node;
    node.id = id;
    node.inputs = std::move(inputs);
    node.output_count = output_count == 0 ? 1 : output_count;
    node.op = std::move(op);
    plan_.nodes.push_back(std::move(node));
    return id;
  }

  // 计算 pts 所在的不变拓扑区间 [valid_start, valid_end)：取所有非离线片段边界中
  // 不大于 pts 的最大值作为 valid_start，大于 pts 的最小值作为 valid_end。
  void compute_valid_interval(const SequenceSpec& spec, Timestamp pts) {
    if (spec.timeline == nullptr) {
      plan_.valid_start = Timestamp{0};
      plan_.valid_end = Timestamp{0};
      return;
    }
    Timestamp lo{0};
    Timestamp hi = Timestamp::max();
    for (const Clip& clip : spec.timeline->clips()) {
      if (clip.offline) {
        continue;
      }
      const Timestamp start = clip.timeline_start;
      const Timestamp end = clip_end(clip);
      if (start <= pts && start > lo) {
        lo = start;
      }
      if (end <= pts && end > lo) {
        lo = end;
      }
      if (start > pts && start < hi) {
        hi = start;
      }
      if (end > pts && end < hi) {
        hi = end;
      }
    }
    plan_.valid_start = lo;
    plan_.valid_end = hi;
  }

  PortRef apply_clip_effects(const SequenceSpec& spec, ClipId clip_id, Timestamp local_ts,
                             PortRef current) {
    const auto it = spec.clip_effects.find(clip_id);
    if (it == spec.clip_effects.end()) {
      return current;
    }
    for (const ClipEffectSpec& fx : it->second) {
      EffectOp op;
      op.kind = fx.kind;
      op.instance_id = fx.instance_id;
      op.local_ts = local_ts;
      op.intensity = fx.intensity;
      current = PortRef{add_node({current}, std::move(op), fx.output_count), 0};
    }
    return current;
  }

  std::optional<PortRef> compile_clip(const SequenceSpec& spec, const Clip& clip, Timestamp pts,
                                      bool in_overlap) {
    const Timestamp local_ts = warp(clip, pts);
    std::optional<PortRef> current;

    if (const auto comp_it = spec.compound_clips.find(clip.id);
        comp_it != spec.compound_clips.end() && comp_it->second != nullptr) {
      current = compile_sequence(*comp_it->second, local_ts);
      if (!current.has_value()) {
        return std::nullopt;
      }
    } else if (clip.is_image) {
      ImageLoadOp load;
      load.clip_id = clip.id;
      load.track_id = clip.track;
      load.source_id = clip.source;
      load.layer = clip.layer;
      const NodeId img_node = add_node({}, std::move(load), 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.source_id = clip.source;
      current = PortRef{add_node({PortRef{img_node, 0}}, std::move(norm), 1), 0};
    } else {
      ClipDecodeOp dec;
      dec.clip_id = clip.id;
      dec.track_id = clip.track;
      dec.source_id = clip.source;
      dec.layer = clip.layer;
      dec.source_ts = local_ts;
      dec.source_in = clip.source_in;
      dec.source_out = clip.source_out;
      dec.speed = clip.speed;
      dec.reversed = clip.reversed;
      dec.is_overlap_transition = in_overlap;
      const NodeId dec_node = add_node({}, std::move(dec), 1);
      ColorNormalizeOp norm;
      norm.clip_id = clip.id;
      norm.source_id = clip.source;
      current = PortRef{add_node({PortRef{dec_node, 0}}, std::move(norm), 1), 0};
    }

    return apply_clip_effects(spec, clip.id, local_ts, *current);
  }

  struct TrackCompiled {
    PortRef output;
    ClipId primary_clip = 0;
    std::uint32_t layer = 0;
  };

  struct TrackMemoKey {
    const SequenceSpec* spec = nullptr;
    TrackId track = 0;
    std::int64_t pts_ns = 0;
    bool operator==(const TrackMemoKey& other) const noexcept = default;
  };

  struct TrackMemoHash {
    std::size_t operator()(const TrackMemoKey& k) const noexcept {
      std::size_t h = std::hash<const void*>{}(k.spec);
      h ^= std::hash<TrackId>{}(k.track) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      h ^= std::hash<std::int64_t>{}(k.pts_ns) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
      return h;
    }
  };

  std::optional<TrackCompiled> compile_track(const SequenceSpec& spec, TrackId track,
                                             Timestamp pts) {
    const TrackMemoKey memo_key{&spec, track, pts.count()};
    if (const auto found = track_memo_.find(memo_key); found != track_memo_.end()) {
      return found->second;
    }
    if (spec.timeline == nullptr) {
      return std::nullopt;
    }
    const TrackQuery query = spec.timeline->query_track(track, pts);
    if (query.clips.empty()) {
      return std::nullopt;
    }

    const TrackModifierSpec* modifier = nullptr;
    if (const auto mod_it = spec.track_modifiers.find(track); mod_it != spec.track_modifiers.end()) {
      modifier = &mod_it->second;
    }

    if (query.clips.size() == 1) {
      const Clip& clip = *query.clips[0].clip;
      const std::optional<PortRef> out = compile_clip(spec, clip, pts, /*in_overlap=*/false);
      if (!out.has_value()) {
        return std::nullopt;
      }
      const TrackCompiled compiled{*out, clip.id, clip.layer};
      track_memo_.emplace(memo_key, compiled);
      return compiled;
    }

    // 多片段交叠转场（2 / 3 / 4 输入）：每个参与片段各自完成解码与 ColorNormalize + 滤镜，
    // 若轨道声明了额外的转场素材（如 Matte 灰度遮罩 / 前景闪白），一并作为额外输入接入。
    std::vector<PortRef> transition_inputs;
    transition_inputs.reserve(query.clips.size() +
                              (modifier != nullptr ? modifier->transition_extra_clips.size() : 0U));
    for (const ActiveClip& active : query.clips) {
      const std::optional<PortRef> compiled_clip =
          compile_clip(spec, *active.clip, pts, /*in_overlap=*/true);
      if (compiled_clip.has_value()) {
        transition_inputs.push_back(*compiled_clip);
      }
    }
    if (modifier != nullptr) {
      for (const Clip& extra : modifier->transition_extra_clips) {
        if (!extra.offline && pts >= extra.timeline_start && pts < clip_end(extra)) {
          const std::optional<PortRef> compiled_extra =
              compile_clip(spec, extra, pts, /*in_overlap=*/true);
          if (compiled_extra.has_value()) {
            transition_inputs.push_back(*compiled_extra);
          }
        }
      }
    }
    if (transition_inputs.empty()) {
      return std::nullopt;
    }

    // 计算交叠区进度：首个片段终点与第二个片段起点界定重叠区间。
    const Clip& first = *query.clips.front().clip;
    const Clip& second = *query.clips[1].clip;
    const Timestamp overlap_start = second.timeline_start;
    const Timestamp overlap_end = std::min(clip_end(first), clip_end(second));
    float progress = 0.0F;
    if (overlap_end > overlap_start) {
      const double ratio = static_cast<double>((pts - overlap_start).count()) /
                           static_cast<double>((overlap_end - overlap_start).count());
      progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
    }

    TransitionOp trans;
    trans.mode = (modifier != nullptr && !modifier->transition_mode.empty())
                     ? modifier->transition_mode
                     : std::string("cross_dissolve");
    trans.progress = progress;
    trans.track_id = track;
    const NodeId trans_node = add_node(std::move(transition_inputs), std::move(trans), 1);
    const TrackCompiled compiled{PortRef{trans_node, 0}, second.id, second.layer};
    track_memo_.emplace(memo_key, compiled);
    return compiled;
  }

  struct PendingLayer {
    PortRef input;
    CompositorLayerDesc desc;
  };

  PortRef flush_compositor(const SequenceSpec& spec, std::vector<PendingLayer>& pending) {
    // 若只有一层且已经是单位变换 + 满不透明（如调节层刚产出），仍可显式包进 CompositorOp
    // 以保证根节点画布尺寸与混合语义统一。
    std::stable_sort(pending.begin(), pending.end(),
                     [](const PendingLayer& a, const PendingLayer& b) {
                       if (a.desc.layer != b.desc.layer) return a.desc.layer < b.desc.layer;
                       if (a.desc.track != b.desc.track) return a.desc.track < b.desc.track;
                       return a.desc.clip < b.desc.clip;
                     });
    std::vector<PortRef> inputs;
    CompositorOp op;
    op.canvas_width = spec.canvas_width;
    op.canvas_height = spec.canvas_height;
    inputs.reserve(pending.size());
    op.layers.reserve(pending.size());
    for (const PendingLayer& item : pending) {
      inputs.push_back(item.input);
      op.layers.push_back(item.desc);
    }
    pending.clear();
    return PortRef{add_node(std::move(inputs), std::move(op), 1), 0};
  }

  std::optional<PortRef> compile_sequence(const SequenceSpec& spec, Timestamp pts) {
    if (spec.timeline == nullptr) {
      return std::nullopt;
    }
    const std::vector<TrackQuery> active_queries = spec.timeline->query(pts);
    if (active_queries.empty()) {
      return std::nullopt;
    }

    // 收集本帧活跃轨道（按 TrackId 升序，由 Timeline::query 保证）。
    std::vector<PendingLayer> pending;
    for (const TrackQuery& q : active_queries) {
      const TrackModifierSpec* modifier = nullptr;
      if (const auto it = spec.track_modifiers.find(q.track); it != spec.track_modifiers.end()) {
        modifier = &it->second;
      }

      if (modifier != nullptr && modifier->is_adjustment_layer) {
        if (pending.empty()) {
          continue;
        }
        PortRef current = flush_compositor(spec, pending);
        for (const ClipEffectSpec& fx : modifier->adjustment_effects) {
          EffectOp op;
          op.kind = fx.kind;
          op.instance_id = fx.instance_id;
          op.local_ts = pts;
          op.intensity = fx.intensity;
          current = PortRef{add_node({current}, std::move(op), fx.output_count), 0};
        }
        CompositorLayerDesc graded_desc;
        graded_desc.track = q.track;
        graded_desc.clip = q.clips.front().clip->id;
        graded_desc.layer = q.clips.front().clip->layer;
        pending.push_back(PendingLayer{current, graded_desc});
        continue;
      }

      const std::optional<TrackCompiled> compiled = compile_track(spec, q.track, pts);
      if (!compiled.has_value()) {
        continue;
      }
      PortRef layer_out = compiled->output;

      if (modifier != nullptr && modifier->matte_source_track.has_value()) {
        const std::optional<TrackCompiled> matte =
            compile_track(spec, *modifier->matte_source_track, pts);
        if (matte.has_value()) {
          const PortRef matte_ref{matte->output.node, modifier->matte_source_port};
          MaskApplyOp mask_op;
          mask_op.invert = modifier->matte_invert;
          layer_out = PortRef{add_node({layer_out, matte_ref}, std::move(mask_op), 1), 0};
        }
      }

      CompositorLayerDesc desc;
      desc.track = q.track;
      desc.clip = compiled->primary_clip;
      desc.layer = compiled->layer;
      if (spec.effect_params != nullptr) {
        if (const LayerTransform* xf = spec.effect_params->find(q.track, compiled->primary_clip);
            xf != nullptr) {
          desc.transform = *xf;
        }
      }
      pending.push_back(PendingLayer{layer_out, desc});
    }

    if (pending.empty()) {
      return std::nullopt;
    }
    return flush_compositor(spec, pending);
  }

  const SequenceSpec& root_spec_;
  RenderPlan plan_;
  std::unordered_map<TrackMemoKey, TrackCompiled, TrackMemoHash> track_memo_;
};

}  // namespace

RenderPlan build_render_plan(const SequenceSpec& spec, Timestamp pts) {
  PlanCompiler compiler(spec);
  return compiler.compile(pts);
}

std::vector<ClipDecodeOp> extract_decode_targets(const RenderPlan& plan) {
  std::vector<ClipDecodeOp> targets;
  for (const RenderNode& node : plan.nodes) {
    if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
      targets.push_back(*dec);
    }
  }
  return targets;
}

bool validate_render_plan(const RenderPlan& plan) noexcept {
  if (plan.nodes.empty()) {
    return plan.root == kInvalidNodeId;
  }
  if (plan.root >= plan.nodes.size()) {
    return false;
  }
  for (std::size_t i = 0; i < plan.nodes.size(); ++i) {
    const RenderNode& node = plan.nodes[i];
    if (node.id != static_cast<NodeId>(i) || node.output_count == 0) {
      return false;
    }
    for (const PortRef& in : node.inputs) {
      // 严格拓扑有序：所有上游节点下标必须严格小于当前节点，天然无环。
      if (in.node >= node.id) {
        return false;
      }
      if (in.port >= plan.nodes[in.node].output_count) {
        return false;
      }
    }
  }
  return true;
}

std::string dump_render_plan(const RenderPlan& plan) {
  std::ostringstream oss;
  char hdr[128];
  std::snprintf(hdr, sizeof(hdr), "RenderPlan(ts=%.3fs, nodes=%zu, root=%u)\n",
                static_cast<double>(plan.timeline_ts.count()) / 1e9, plan.nodes.size(), plan.root);
  oss << hdr;
  for (const RenderNode& node : plan.nodes) {
    oss << "  [" << node.id << "] ";
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, ClipDecodeOp>) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "ClipDecode(clip=%llu src=%llu src_ts=%.3fs overlap=%d)",
                          static_cast<unsigned long long>(op.clip_id),
                          static_cast<unsigned long long>(op.source_id),
                          static_cast<double>(op.source_ts.count()) / 1e9,
                          op.is_overlap_transition ? 1 : 0);
            oss << buf;
          } else if constexpr (std::is_same_v<T, ImageLoadOp>) {
            oss << "ImageLoad(clip=" << op.clip_id << " src=" << op.source_id << ")";
          } else if constexpr (std::is_same_v<T, ColorNormalizeOp>) {
            oss << "ColorNorm(clip=" << op.clip_id << " src=" << op.source_id << ")";
          } else if constexpr (std::is_same_v<T, EffectOp>) {
            oss << "Effect(" << op.kind << " out=" << static_cast<unsigned>(node.output_count)
                << ")";
          } else if constexpr (std::is_same_v<T, TransitionOp>) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "Transition(%s progress=%.3f)", op.mode.c_str(),
                          static_cast<double>(op.progress));
            oss << buf;
          } else if constexpr (std::is_same_v<T, MaskApplyOp>) {
            oss << "MaskApply(invert=" << (op.invert ? 1 : 0) << ")";
          } else if constexpr (std::is_same_v<T, CompositorOp>) {
            oss << "Compositor(" << op.canvas_width << "x" << op.canvas_height
                << " layers=" << op.layers.size() << ")";
          }
        },
        node.op);
    if (!node.inputs.empty()) {
      oss << " <- [";
      for (std::size_t i = 0; i < node.inputs.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << node.inputs[i].node << ":" << static_cast<unsigned>(node.inputs[i].port);
      }
      oss << "]";
    }
    oss << "\n";
  }
  return oss.str();
}

RenderPlan CachedRenderPlanBuilder::build(const SequenceSpec& spec, Timestamp pts) {
  const bool can_reuse = has_cache_ && !cached_has_compound_ &&
                         cached_timeline_ == spec.timeline && cached_version_ == spec.version &&
                         spec.compound_clips.empty() && pts >= cached_plan_.valid_start &&
                         pts < cached_plan_.valid_end;
  if (can_reuse) {
    ++cache_hits_;
    RenderPlan out = cached_plan_;
    out.timeline_ts = pts;
    for (const CachedDecodeBinding& binding : decode_bindings_) {
      auto& dec = std::get<ClipDecodeOp>(out.nodes[binding.node_id].op);
      dec.source_ts = warp(binding.clip, pts);
    }
    for (const CachedTransitionBinding& binding : transition_bindings_) {
      auto& trans = std::get<TransitionOp>(out.nodes[binding.node_id].op);
      if (binding.end > binding.start) {
        const double ratio = static_cast<double>((pts - binding.start).count()) /
                             static_cast<double>((binding.end - binding.start).count());
        trans.progress = static_cast<float>(std::clamp(ratio, 0.0, 1.0));
      }
    }
    if (spec.effect_params != nullptr) {
      for (RenderNode& node : out.nodes) {
        if (auto* comp = std::get_if<CompositorOp>(&node.op)) {
          for (CompositorLayerDesc& layer : comp->layers) {
            if (const LayerTransform* xf = spec.effect_params->find(layer.track, layer.clip);
                xf != nullptr) {
              layer.transform = *xf;
            }
          }
        }
      }
    }
    return out;
  }

  ++cache_misses_;
  RenderPlan fresh = build_render_plan(spec, pts);
  cached_plan_ = fresh;
  cached_timeline_ = spec.timeline;
  cached_version_ = spec.version;
  cached_has_compound_ = !spec.compound_clips.empty();
  decode_bindings_.clear();
  transition_bindings_.clear();

  if (spec.timeline != nullptr && !cached_has_compound_) {
    for (const RenderNode& node : fresh.nodes) {
      if (const auto* dec = std::get_if<ClipDecodeOp>(&node.op)) {
        for (const Clip& clip : spec.timeline->clips()) {
          if (clip.id == dec->clip_id) {
            decode_bindings_.push_back(CachedDecodeBinding{node.id, clip});
            break;
          }
        }
      } else if (const auto* trans = std::get_if<TransitionOp>(&node.op)) {
        const TrackQuery q = spec.timeline->query_track(trans->track_id, pts);
        if (q.clips.size() >= 2) {
          const Timestamp start = q.clips[1].clip->timeline_start;
          const Timestamp end =
              std::min(clip_end(*q.clips[0].clip), clip_end(*q.clips[1].clip));
          transition_bindings_.push_back(CachedTransitionBinding{node.id, start, end});
        }
      }
    }
    has_cache_ = true;
  } else {
    has_cache_ = false;
  }

  return fresh;
}

}  // namespace mediaflow::core
