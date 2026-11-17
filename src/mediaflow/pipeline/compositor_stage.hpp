#pragma once

// CompositorStage：多轨有序合成（design D-C / D14）。
//
// 基类 EffectStage 等齐全部轨道并按 (layer, track, clip_id) 全序排序；
// 本阶段把有序图层一次性提交给 hal::IRenderer：GPU 合成 pass 串行执行，
// fence 随 GpuTexture 流转，下游在就绪后才消费。
//
// 契约：
// 1. 空图层不提交渲染（返回 missing），由上层决定空帧/背景策略。
// 2. 失败轨道的占位帧从渲染器输出纹理池取得，占位策略由装配期显式声明。
// 3. 不读 token.output_kind；质量/格式差异只体现在 RendererConfig 与图组成。

#include <optional>
#include <string_view>
#include <vector>

#include "mediaflow/core/runtime/effect_stage.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::pipeline {

struct CompositorConfig {
  hal::RendererConfig renderer;
  hal::BlendMode blend = hal::BlendMode::source_over;
  std::uint32_t placeholder_layer = 0;
  double placeholder_alpha = 1.0;
};

class CompositorStage final : public core::EffectStage {
 public:
  CompositorStage(std::string_view name, core::Executor& executor,
                  std::vector<core::TrackId> tracks, hal::IRenderer& renderer,
                  CompositorConfig config, core::TrackFallbackConfig fallback = {});
  ~CompositorStage() override = default;

  CompositorStage(const CompositorStage&) = delete;
  CompositorStage& operator=(const CompositorStage&) = delete;

  const CompositorConfig& config() const noexcept { return config_; }
  // 成功提交渲染的次数（诊断用；configure 失败与空图层不计数）。
  std::size_t renders() const noexcept { return renders_; }

 protected:
  core::Task<core::StageResult> on_render(const core::Token& token,
                                          const std::vector<core::TrackResult>& tracks,
                                          const core::OrderedLayers& layers) override;
  std::optional<core::LayerSample> on_placeholder(const core::Token& token,
                                                  const core::TrackResult& track) override;

 private:
  hal::IRenderer& renderer_;
  CompositorConfig config_;
  bool configured_ = false;
  std::size_t renders_ = 0;
};

}  // namespace mediaflow::pipeline
