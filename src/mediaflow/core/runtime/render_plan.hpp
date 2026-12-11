// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 每帧声明式微计算图（RenderPlan IR）：
//
// 核心思想：
// 1. 将「时间线/节点图拓扑」与「重型解码/GPU 资源生命周期」彻底正交解耦；
// 2. 给定任意 pts，纯函数 build_render_plan() 只产出本帧真正活跃的 3~15 个轻量值节点
//    （不含任何裸指针、解码器、文件句柄、锁或显存资源），天然支持跨线程快照传递；
// 3. 统一自然表达：
//    - 非活跃轨道零节点、零扇出；
//    - 2/3/4 输入交叠转场（每个参与片段各自先过 ColorNormalizeOp 与单片段滤镜，再汇入 TransitionOp）；
//    - 调节层（Adjustment Layer，收口下方已合图并施加滤镜后继续向上叠加）；
//    - 跨轨遮罩（Track Matte）与 1-to-N 扇出共享（同一帧内复用同一个 NodeId）；
//    - 无限层复合片段嵌套（Compound Clip，递归编译子时间线并叠加变速/倒放时间映射）；
//    - Dry-Run 前瞻预热（对 pts + dir * lookahead 跑同一纯函数并提取全部 ClipDecodeOp）。
// 4. 本头属于平台无关核心层，零 OS SDK / FFmpeg / HAL 头文件依赖。

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/timeline/timeline.hpp"

namespace mediaflow::core {

using NodeId = std::uint32_t;
using PortIndex = std::uint8_t;

inline constexpr NodeId kInvalidNodeId = std::numeric_limits<NodeId>::max();

// 精确指向某上游节点的某个输出口（支持多 Outlet 与 1-to-N 扇出）。
struct PortRef {
  NodeId node = kInvalidNodeId;
  PortIndex port = 0;

  bool operator==(const PortRef& other) const noexcept = default;
};

// ---- 各算子纯值参数 ------------------------------------------------------

struct ClipDecodeOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  SourceId source_id = 0;
  std::uint32_t layer = 0;
  Timestamp source_ts{0};
  Timestamp source_in{0};
  Timestamp source_out{0};
  double speed = 1.0;
  bool reversed = false;
  // 若该解码参与交叠转场（需双/多路并发不可被抢占），标记为 true 供预热器采用两段式策略。
  bool is_overlap_transition = false;
};

struct ImageLoadOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  SourceId source_id = 0;
  std::uint32_t layer = 0;
};

// 将原始解码帧或图片帧归一化到统一工作空间（BGRA8 / BT.709 / 展示朝向与 SAR）。
// 运行期由执行器结合每帧动态 FrameMeta（实际宽/高/像素格式/色域）执行，不写死建图期尺寸。
struct ColorNormalizeOp {
  ClipId clip_id = 0;
  SourceId source_id = 0;
};

struct EffectOp {
  std::string kind;
  std::uint64_t instance_id = 0;
  Timestamp local_ts{0};
  double intensity = 1.0;
};

struct TransitionOp {
  std::string mode = "cross_dissolve";
  float progress = 0.0F;
  TrackId track_id = 0;
};

struct MaskApplyOp {
  bool invert = false;
};

struct CompositorLayerDesc {
  TrackId track = 0;
  ClipId clip = 0;
  std::uint32_t layer = 0;
  LayerTransform transform{};
  double opacity = 1.0;
};

struct CompositorOp {
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::vector<CompositorLayerDesc> layers;
};

using RenderOp = std::variant<ClipDecodeOp, ImageLoadOp, ColorNormalizeOp, EffectOp, TransitionOp,
                              MaskApplyOp, CompositorOp>;

struct RenderNode {
  NodeId id = 0;
  std::vector<PortRef> inputs;
  PortIndex output_count = 1;
  RenderOp op;
};

struct RenderPlan {
  Timestamp timeline_ts{0};
  // 当前拓扑模板的有效时间区间 [valid_start, valid_end)：只要下一帧 pts 落在此区间内且
  // 时间线版本未变，可直接复用拓扑结构、仅原地刷新时间戳与转场进度。
  Timestamp valid_start{0};
  Timestamp valid_end{0};
  std::vector<RenderNode> nodes;
  NodeId root = kInvalidNodeId;

  bool empty() const noexcept { return nodes.empty() || root == kInvalidNodeId; }
};

// ---- 声明式规划输入（扩展 Timeline 的编辑期元信息）-------------------------

struct SequenceSpec;

struct ClipEffectSpec {
  std::string kind;
  std::uint64_t instance_id = 0;
  PortIndex output_count = 1;  // 如 AI 抠像设为 2（port 0 = RGB，port 1 = AlphaMask）
  double intensity = 1.0;
};

struct TrackModifierSpec {
  // 调节层：先将下方已积累图层合成为中间底图，施加 effects 后作为新底图继续向上叠加。
  bool is_adjustment_layer = false;
  std::vector<ClipEffectSpec> adjustment_effects;

  // 跨轨遮罩（Track Matte）：引用另一条轨的指定输出口（如 AI 抠像的 port 1）作为本轨遮罩。
  std::optional<TrackId> matte_source_track;
  PortIndex matte_source_port = 0;
  bool matte_invert = false;

  // 交叠转场扩展：默认 cross_dissolve；可选第 3/4 输入转场素材（如 Luma Wipe Matte / Overlay）。
  std::string transition_mode = "cross_dissolve";
  std::vector<Clip> transition_extra_clips;
};

struct SequenceSpec {
  const Timeline* timeline = nullptr;
  std::uint32_t canvas_width = 1280;
  std::uint32_t canvas_height = 720;
  std::uint64_t version = 0;
  const EffectParams* effect_params = nullptr;
  // 按 ClipId 附加的单片段滤镜列表。
  std::unordered_map<ClipId, std::vector<ClipEffectSpec>> clip_effects;
  // 按 ClipId 绑定的复合片段子序列（存在该项则视为 Compound Clip，递归编译）。
  std::unordered_map<ClipId, std::shared_ptr<const SequenceSpec>> compound_clips;
  // 按 TrackId 附加的轨道修饰（调节层 / 跨轨遮罩 / 转场模式与额外转场素材）。
  std::unordered_map<TrackId, TrackModifierSpec> track_modifiers;
};

// ---- 纯函数规划、校验、Dry-Run 依赖提取与诊断打印 -------------------------

// 纯函数：按 pts 为整条序列构建精确的本帧微 DAG（仅含活跃节点，零重资源）。
RenderPlan build_render_plan(const SequenceSpec& spec, Timestamp pts);

// Dry-Run 依赖提取：扫出 plan 中全部 ClipDecodeOp（穿透复合片段嵌套、转场与跨轨遮罩）。
std::vector<ClipDecodeOp> extract_decode_targets(const RenderPlan& plan);

// 校验 RenderPlan 的 DAG 不变量（严格拓扑序、输入端口不越界、root 有效）。
bool validate_render_plan(const RenderPlan& plan) noexcept;

// 生成可读的微图转储文本（用于日志排查与单测诊断）。
std::string dump_render_plan(const RenderPlan& plan);

// 带区间模板缓存的规划器：同区间同版本内直接复用节点拓扑，仅原地更新时间戳与转场进度。
class CachedRenderPlanBuilder {
 public:
  RenderPlan build(const SequenceSpec& spec, Timestamp pts);

  void invalidate() noexcept { has_cache_ = false; }

  std::uint64_t cache_hits() const noexcept { return cache_hits_; }
  std::uint64_t cache_misses() const noexcept { return cache_misses_; }

 private:
  struct CachedDecodeBinding {
    NodeId node_id = kInvalidNodeId;
    Clip clip{};
  };
  struct CachedTransitionBinding {
    NodeId node_id = kInvalidNodeId;
    Timestamp start{0};
    Timestamp end{0};
  };

  bool has_cache_ = false;
  const Timeline* cached_timeline_ = nullptr;
  std::uint64_t cached_version_ = 0;
  bool cached_has_compound_ = false;
  RenderPlan cached_plan_;
  std::vector<CachedDecodeBinding> decode_bindings_;
  std::vector<CachedTransitionBinding> transition_bindings_;
  std::uint64_t cache_hits_ = 0;
  std::uint64_t cache_misses_ = 0;
};

}  // namespace mediaflow::core
