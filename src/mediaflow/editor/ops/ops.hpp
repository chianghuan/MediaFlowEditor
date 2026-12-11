// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// RenderPlan 算子执行上下文与共享帧类型。
//
// 每个 RenderOp 都实现为独立算子函数：
//   eval_xxx(OpContext&, const XxxOp&, std::span<const EvaluatedInput>, const VideoToken&)
// 算子只依赖 OpContext 暴露的服务（解码会话 / 缓冲池 / 渲染器 / 素材表），
// 不感知 RenderGraphEvaluator::Impl 的其它成员，因此新增 op 只需新增一个 .cpp。

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_graph_executor.hpp"
#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/editor/content.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/hal/image_decoder.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/pipeline/clip_session_manager.hpp"
#include "mediaflow/pipeline/simd/pixel_kernels.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::editor {

struct SourceProbeCache;

// 工作色彩空间：BT.709 / SDR / full range / 8bit。
inline constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709,
                                              hal::TransferFunction::sdr,
                                              hal::MatrixCoefficients::identity,
                                              hal::ColorRange::full, hal::BitDepth::bit8};

// 每帧动态携带的解码元数据包裹：消除下游归一化/合成对建图期固定分辨率与格式的耦合。
struct DynamicDecodedPacket {
  core::FrameRef raw_frame;
  hal::TextureKind kind = hal::TextureKind::cpu_buffer;
  pipeline::PixelLayout layout = pipeline::PixelLayout::yuv420p;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  hal::ColorInfo color{};
  int rotation_cw = 0;
  bool flip_horizontal = false;
  double sar_scale_x = 1.0;
  double sar_scale_y = 1.0;
};

// CPU 侧 BGRA8 纹理载荷：像素存储与 hal::GpuTexture 视图同生命周期。
struct CpuTextureStorage {
  hal::GpuTexture texture;
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits dynamic_packet_traits();
core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height);

std::optional<hal::PixelFormat> hal_pixel_format_from_layout(pipeline::PixelLayout layout) noexcept;
pipeline::PixelLayout pixel_layout_from_hal(hal::PixelFormat fmt) noexcept;
std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept;

// 算子共享上下文：所有 op 实现的服务入口，内部持有解码会话表、缓冲池与渲染器配置状态。
class OpContext {
 public:
  OpContext(EditorRuntime& runtime, hal::IRenderer& renderer,
            const pipeline::ClipSessionManagerConfig& session_config);
  ~OpContext();

  OpContext(const OpContext&) = delete;
  OpContext& operator=(const OpContext&) = delete;

  // 按 ClipId 隔离的串行执行器：解码与 IO 各自独立，避免跨片段互相阻塞。
  core::SerialExecutor& clip_decode_exec(core::ClipId clip_id);
  core::SerialExecutor& clip_io_exec(core::ClipId clip_id);

  // GPU 算子走渲染上下文执行器，纯 CPU 路径退回通用渲染执行器。
  core::Executor& gpu_or_render_exec() noexcept;

  // 按输出分辨率分桶的 CPU BGRA8 缓冲池。
  core::FrameBufferPool& cpu_bgra_pool(std::uint32_t width, std::uint32_t height);

  // 幂等配置渲染器输出尺寸与纹理形态（native_texture / cpu_buffer）。
  core::Status ensure_renderer_configured(std::uint32_t width, std::uint32_t height);

  pipeline::ClipSessionManager& sessions() noexcept { return *session_manager_; }
  SourceProbeCache* probe_cache() noexcept { return probe_cache_.get(); }

  // 解析 SourceId 对应的素材文件路径（未登记返回 std::nullopt）。
  std::optional<std::string> source_path(core::SourceId source_id);

  void shutdown() noexcept;

  EditorRuntime& runtime;
  hal::IRenderer& renderer;
  core::FrameBufferPool packet_pool;
  std::vector<std::unique_ptr<hal::IImageDecoder>> image_decoders;

  std::mutex sources_mutex;
  std::unordered_map<core::SourceId, SourceEntry> sources;

  std::mutex image_cache_mutex;
  std::unordered_map<core::SourceId, core::FrameRef> image_cache;

  // 预览接 GPU SwapChain 时为 true，离线导出/CPU 回读时为 false。
  bool prefer_gpu_native_output = false;

 private:
  std::mutex exec_mutex_;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_decode_execs_;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_io_execs_;

  std::mutex cpu_pools_mutex_;
  std::unordered_map<std::uint64_t, std::unique_ptr<core::FrameBufferPool>> cpu_pools_;

  bool renderer_configured_ = false;
  std::uint32_t configured_w_ = 0;
  std::uint32_t configured_h_ = 0;
  hal::TextureKind configured_kind_ = hal::TextureKind::cpu_buffer;

  // 声明顺序：会话管理器与探测缓存排在执行器表之后，
  // 析构时会话先于其引用的 IO / 解码执行器销毁。
  std::unique_ptr<SourceProbeCache> probe_cache_;
  std::unique_ptr<pipeline::ClipSessionManager> session_manager_;
};

// ---- 算子实现（每个 op 一个 .cpp） ------------------------------------

core::Task<core::NodeOutputs> eval_clip_decode(OpContext& ctx, const core::ClipDecodeOp& op,
                                               std::span<const core::EvaluatedInput> inputs,
                                               const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_image_load(OpContext& ctx, const core::ImageLoadOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_color_normalize(
    OpContext& ctx, const core::ColorNormalizeOp& op,
    std::span<const core::EvaluatedInput> inputs, const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_transition(OpContext& ctx, const core::TransitionOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_compositor(OpContext& ctx, const core::CompositorOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_effect(OpContext& ctx, const core::EffectOp& op,
                                          std::span<const core::EvaluatedInput> inputs,
                                          const core::VideoToken& token);

core::Task<core::NodeOutputs> eval_mask_apply(OpContext& ctx, const core::MaskApplyOp& op,
                                              std::span<const core::EvaluatedInput> inputs,
                                              const core::VideoToken& token);

}  // namespace mediaflow::editor
