// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// RenderGraphEvaluator：RenderPlan 架构的真实音视频执行后端。
//
// 职责：
// 1. 实现 core::IRenderNodeEvaluator，将纯数据 RenderPlan 节点映射到真实解码、
//    动态 FrameMeta 色彩与朝向归一化、GPU/CPU 多输入转场混合与最终画布合成；
// 2. 内置 5 态 ClipSessionManager（cold / warm_l0 / warm_l1 / active / cooldown），
//    按 ClipId 隔离解码会话（彻底消除同源交叠转场的 seek 抖动），并在同源硬切时
//    零重开原地过户 cooldown 会话；
// 3. 提供 Dry-Run 前瞻预热入口 prewarm_dry_run()：用同一纯函数 build_render_plan()
//    探测未来窗口内的全部 ClipDecodeOp，穿透嵌套复合片段与交叠转场；
// 4. 平台无关实现（零 OS SDK / Vulkan / Metal 头文件），同时支持 Vulkan/Metal
//    native_texture 零回读与 CPU SIMD 兜底。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/pipeline/clip_session_manager.hpp"

namespace mediaflow::editor {

struct RenderGraphConfig {
  pipeline::ClipSessionManagerConfig session_config{};
  // Dry-Run 前瞻预热窗口（默认 2 秒）。
  std::chrono::milliseconds prewarm_lookahead{2000};
  // 输出纹理形态：预览接 GPU SwapChain 时为 native_texture，离线导出/CPU 回读时为 cpu_buffer。
  bool prefer_gpu_native_output = false;
};

class RenderGraphEvaluator final : public core::IRenderNodeEvaluator {
 public:
  RenderGraphEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                       RenderGraphConfig config = {});
  ~RenderGraphEvaluator() override;

  RenderGraphEvaluator(const RenderGraphEvaluator&) = delete;
  RenderGraphEvaluator& operator=(const RenderGraphEvaluator&) = delete;

  // 更新当前草稿素材表（用于解析 SourceId -> 文件路径）；轻量操作，不触发重资源打开。
  void set_sources(std::unordered_map<core::SourceId, SourceEntry> sources);

  // 按当前草稿有效视频轨道数动态按比例调节非活跃 cooldown 槽数上限。
  void set_track_count(std::size_t track_count) noexcept;

  // 预览/导出热切换时动态切换合成输出形态（native_texture vs cpu_buffer）。
  void set_prefer_gpu_native_output(bool prefer_native) noexcept;

  // ---- core::IRenderNodeEvaluator --------------------------------------
  core::Executor& executor_for(const core::RenderNode& node) noexcept override;
  core::Task<core::NodeOutputs> evaluate(const core::RenderNode& node,
                                         const std::vector<core::EvaluatedInput>& inputs,
                                         const core::VideoToken& token) override;

  // Dry-Run 前瞻预热：对 spec 在 playhead + dir * lookahead 上跑一次纯函数 build_render_plan，
  // 精准将即将出场的 Clip（含复合片段内部与交叠转场）推入 ClipSessionManager 预热窗口。
  // include_now_clips=true 时同时预热 playhead 当前帧的冷片段（用于 compile() 后的零阻塞首拍预热）。
  void prewarm_dry_run(const core::SequenceSpec& spec, core::Timestamp playhead, int direction = 1,
                       bool keyframe_scrub_mode = false, bool include_now_clips = false);

  // ---- EpochBarrier / 播放控制面协同 ------------------------------------
  void abort_in_flight(bool permanent = false) noexcept;
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target);
  core::Status position_sources(const PlayerContent& content, std::uint64_t epoch,
                                std::chrono::nanoseconds target, const core::ScrubHint& hint,
                                bool force_reposition = false);
  core::Status reset_local(const PlayerContent& content, std::uint64_t epoch,
                           std::chrono::nanoseconds target);
  void resume(std::uint64_t epoch);

  std::uint64_t total_reader_seeks() const noexcept;
  std::uint64_t total_decoder_flushes() const noexcept;

  // 主动回收过期 cooldown 或清空全部空闲会话。
  std::size_t gc_expired() noexcept;
  void clear_idle() noexcept;
  void shutdown() noexcept;

  pipeline::ClipSessionState session_state(core::ClipId clip_id) const noexcept;
  pipeline::ClipSessionStats session_stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::editor
