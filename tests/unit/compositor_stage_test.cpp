#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/hal/mock/mock_backends.hpp"
#include "mediaflow/hal/mock/mock_renderer.hpp"
#include "mediaflow/pipeline/compositor_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::CompositorConfig;
using mediaflow::pipeline::CompositorStage;

enum class SourceMode {
  ok,
  missing,
  failed,
};

// 产出单图层样本的轨道末端。纹理取自同一个渲染上下文，并用 native_texture
// 指针作为轨迹标记，便于在 mock 记录中验证图层顺序。
class SampleSourceStage final : public core::Stage {
 public:
  SampleSourceStage(core::Executor& executor, hal::IGpuContext& context,
                    hal::TextureDescriptor descriptor, SourceMode mode, std::uintptr_t tag,
                    std::uint32_t layer, core::ClipId clip, double alpha = 1.0,
                    core::LayerTransform transform = {})
      : Stage("sample-source", executor),
        context_(context),
        descriptor_(descriptor),
        mode_(mode),
        tag_(tag),
        layer_(layer),
        clip_(clip),
        alpha_(alpha),
        transform_(transform) {}

 protected:
  core::Task<core::StageResult> on_execute(const core::Token& /*token*/) override {
    if (mode_ == SourceMode::missing) {
      co_return core::StageResult::missing();
    }
    if (mode_ == SourceMode::failed) {
      co_return core::StageResult::failed(core::StageError::execution_failed);
    }
    core::BufferHandle handle = context_.texture_pool(descriptor_).acquire();
    if (!handle.valid()) {
      co_return core::StageResult::failed(core::StageError::execution_failed);
    }
    if (auto* texture = handle.as<hal::GpuTexture>(); texture != nullptr) {
      texture->native_texture = reinterpret_cast<const void*>(tag_);
    }

    core::LayerSample sample;
    sample.frame = core::FrameRef(std::move(handle));
    sample.layer = layer_;
    sample.clip = clip_;
    sample.alpha = alpha_;
    sample.transform = transform_;
    std::vector<core::LayerSample> samples;
    samples.push_back(std::move(sample));
    co_return core::StageResult::success(std::move(samples));
  }

 private:
  hal::IGpuContext& context_;
  hal::TextureDescriptor descriptor_;
  SourceMode mode_;
  std::uintptr_t tag_;
  std::uint32_t layer_;
  core::ClipId clip_;
  double alpha_;
  core::LayerTransform transform_;
};

class RecordingFailureSink final : public core::TrackFailureSink {
 public:
  void on_track_failure(const core::Token& /*token*/, const core::TrackFailure& failure) override {
    failures.push_back(failure);
  }

  std::vector<core::TrackFailure> failures;
};

constexpr std::uintptr_t kTagTrack1 = 111;
constexpr std::uintptr_t kTagTrack2 = 222;
constexpr std::uintptr_t kTagTrack3 = 333;

hal::TextureDescriptor texture_descriptor() {
  hal::TextureDescriptor descriptor;
  descriptor.kind = hal::TextureKind::native_texture;
  descriptor.format = hal::PixelFormat::rgba8;
  descriptor.width = 64;
  descriptor.height = 64;
  return descriptor;
}

CompositorConfig compositor_config() {
  CompositorConfig config;
  config.renderer.output = texture_descriptor();
  config.renderer.output_color = {};
  return config;
}

std::unique_ptr<hal::IRenderer> make_renderer() {
  return hal::mediaflow_hal_create_mock_renderer(std::chrono::milliseconds(2));
}

std::uintptr_t texture_tag(const hal::RenderLayer& layer) {
  const auto* texture = layer.texture.as<hal::GpuTexture>();
  return texture == nullptr ? 0 : reinterpret_cast<std::uintptr_t>(texture->native_texture);
}

}  // namespace

TEST(CompositorStage, PreservesLayerOrderAndParameters) {
  core::InlineExecutor executor;
  std::unique_ptr<hal::IRenderer> renderer = make_renderer();
  hal::MockRenderer* probe = hal::mock_renderer(*renderer);
  ASSERT_TRUE(probe != nullptr);

  const hal::TextureDescriptor descriptor = texture_descriptor();
  core::FlowBuilder builder;
  auto& track1 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack1, 5, 100, 0.5,
                                                       core::LayerTransform{2.0, 2.0, 10.0, 20.0});
  auto& track2 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack2, 1, 300);
  auto& track3 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack3, 1, 200);
  auto& compositor = builder.add_stage<CompositorStage>(
      "compositor", executor, std::vector<core::TrackId>{1, 2, 3}, *renderer, compositor_config());
  EXPECT_EQ(builder.connect(track1, compositor), core::FlowError::none);
  EXPECT_EQ(builder.connect(track2, compositor), core::FlowError::none);
  EXPECT_EQ(builder.connect(track3, compositor), core::FlowError::none);
  EXPECT_EQ(builder.set_output(compositor), core::FlowError::none);

  core::FlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());

  core::Token token;
  token.epoch = 7;
  token.timeline_ts = std::chrono::milliseconds(42);
  const core::StageResult result = core::sync_wait(built.flow.execute(token));
  ASSERT_EQ(result.status, core::StageStatus::ok);
  EXPECT_TRUE(result.frame.valid());
  EXPECT_EQ(compositor.renders(), static_cast<std::size_t>(1));

  ASSERT_EQ(probe->render_count(), static_cast<std::size_t>(1));
  const hal::MockRenderCall* call = probe->last_call();
  ASSERT_TRUE(call != nullptr);
  EXPECT_EQ(call->pts, std::chrono::milliseconds(42));
  EXPECT_EQ(call->epoch, static_cast<std::uint64_t>(7));
  ASSERT_EQ(call->layers.size(), static_cast<std::size_t>(3));

  // 全序：(layer=1, clip=200) → (layer=1, clip=300) → (layer=5, clip=100)
  EXPECT_EQ(texture_tag(call->layers[0]), kTagTrack3);
  EXPECT_EQ(texture_tag(call->layers[1]), kTagTrack2);
  EXPECT_EQ(texture_tag(call->layers[2]), kTagTrack1);

  // 参数透传：透明度、混合模式与列主序变换。
  EXPECT_NEAR(call->layers[2].opacity, 0.5, 1e-6);
  EXPECT_TRUE(call->layers[2].blend == hal::BlendMode::source_over);
  EXPECT_NEAR(call->layers[2].transform[0], 2.0, 1e-6);
  EXPECT_NEAR(call->layers[2].transform[5], 2.0, 1e-6);
  EXPECT_NEAR(call->layers[2].transform[12], 10.0, 1e-6);
  EXPECT_NEAR(call->layers[2].transform[13], 20.0, 1e-6);
}

TEST(CompositorStage, UsesPlaceholderForFailedTrack) {
  core::InlineExecutor executor;
  std::unique_ptr<hal::IRenderer> renderer = make_renderer();
  hal::MockRenderer* probe = hal::mock_renderer(*renderer);
  ASSERT_TRUE(probe != nullptr);

  RecordingFailureSink sink;
  core::TrackFallbackConfig fallback;
  fallback.policy = core::FallbackPolicy::placeholder;
  fallback.failure_sink = &sink;

  CompositorConfig config = compositor_config();
  config.placeholder_layer = 0;

  const hal::TextureDescriptor descriptor = texture_descriptor();
  core::FlowBuilder builder;
  auto& track10 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack1, 2, 5);
  auto& track20 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::failed, 0, 0, 0);
  auto& compositor =
      builder.add_stage<CompositorStage>("compositor", executor,
                                         std::vector<core::TrackId>{10, 20}, *renderer, config,
                                         fallback);
  EXPECT_EQ(builder.connect(track10, compositor), core::FlowError::none);
  EXPECT_EQ(builder.connect(track20, compositor), core::FlowError::none);
  EXPECT_EQ(builder.set_output(compositor), core::FlowError::none);

  core::FlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());

  core::Token token;
  token.epoch = 1;
  const core::StageResult result = core::sync_wait(built.flow.execute(token));
  ASSERT_EQ(result.status, core::StageStatus::ok);

  const hal::MockRenderCall* call = probe->last_call();
  ASSERT_TRUE(call != nullptr);
  ASSERT_EQ(call->layers.size(), static_cast<std::size_t>(2));
  // 占位层 layer=0 排在真实层 layer=2 之前，且纹理有效。
  EXPECT_TRUE(call->layers[0].texture.valid());
  EXPECT_NEAR(call->layers[0].opacity, 1.0, 1e-6);
  EXPECT_EQ(texture_tag(call->layers[1]), kTagTrack1);

  ASSERT_EQ(sink.failures.size(), static_cast<std::size_t>(1));
  EXPECT_EQ(sink.failures[0].track, static_cast<core::TrackId>(20));
  EXPECT_TRUE(sink.failures[0].error == core::StageError::execution_failed);
}

TEST(CompositorStage, SkipsFailedTrackWhenPolicyIsSkip) {
  core::InlineExecutor executor;
  std::unique_ptr<hal::IRenderer> renderer = make_renderer();
  hal::MockRenderer* probe = hal::mock_renderer(*renderer);
  ASSERT_TRUE(probe != nullptr);

  const hal::TextureDescriptor descriptor = texture_descriptor();
  core::FlowBuilder builder;
  auto& track1 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack1, 2, 5);
  auto& track2 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::failed, 0, 0, 0);
  auto& compositor =
      builder.add_stage<CompositorStage>("compositor", executor,
                                         std::vector<core::TrackId>{10, 20}, *renderer,
                                         compositor_config(), core::TrackFallbackConfig{});
  EXPECT_EQ(builder.connect(track1, compositor), core::FlowError::none);
  EXPECT_EQ(builder.connect(track2, compositor), core::FlowError::none);
  EXPECT_EQ(builder.set_output(compositor), core::FlowError::none);

  core::FlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());
  core::Token token;
  token.epoch = 1;
  const core::StageResult result = core::sync_wait(built.flow.execute(token));
  ASSERT_EQ(result.status, core::StageStatus::ok);

  const hal::MockRenderCall* call = probe->last_call();
  ASSERT_TRUE(call != nullptr);
  EXPECT_EQ(call->layers.size(), static_cast<std::size_t>(1));
}

TEST(CompositorStage, SkipsRenderWhenNoLayers) {
  core::InlineExecutor executor;
  std::unique_ptr<hal::IRenderer> renderer = make_renderer();
  hal::MockRenderer* probe = hal::mock_renderer(*renderer);
  ASSERT_TRUE(probe != nullptr);

  const hal::TextureDescriptor descriptor = texture_descriptor();
  core::FlowBuilder builder;
  auto& track1 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::missing, 0, 0, 0);
  auto& track2 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::missing, 0, 0, 0);
  auto& compositor =
      builder.add_stage<CompositorStage>("compositor", executor,
                                         std::vector<core::TrackId>{1, 2}, *renderer,
                                         compositor_config());
  EXPECT_EQ(builder.connect(track1, compositor), core::FlowError::none);
  EXPECT_EQ(builder.connect(track2, compositor), core::FlowError::none);
  EXPECT_EQ(builder.set_output(compositor), core::FlowError::none);

  core::FlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());
  core::Token token;
  token.epoch = 1;
  const core::StageResult result = core::sync_wait(built.flow.execute(token));
  EXPECT_EQ(result.status, core::StageStatus::missing);
  EXPECT_EQ(probe->render_count(), static_cast<std::size_t>(0));
  EXPECT_EQ(compositor.renders(), static_cast<std::size_t>(0));
}

TEST(CompositorStage, ReportsRenderFailure) {
  core::InlineExecutor executor;
  std::unique_ptr<hal::IRenderer> renderer = make_renderer();
  hal::MockRenderer* probe = hal::mock_renderer(*renderer);
  ASSERT_TRUE(probe != nullptr);
  probe->fail_next(core::ErrorCode::render_failed);

  const hal::TextureDescriptor descriptor = texture_descriptor();
  core::FlowBuilder builder;
  auto& track1 = builder.add_stage<SampleSourceStage>(executor, renderer->context(), descriptor,
                                                       SourceMode::ok, kTagTrack1, 1, 5);
  auto& compositor =
      builder.add_stage<CompositorStage>("compositor", executor,
                                         std::vector<core::TrackId>{1}, *renderer,
                                         compositor_config());
  EXPECT_EQ(builder.connect(track1, compositor), core::FlowError::none);
  EXPECT_EQ(builder.set_output(compositor), core::FlowError::none);

  core::FlowBuildResult built = builder.build();
  ASSERT_TRUE(built.ok());
  core::Token token;
  token.epoch = 1;
  const core::StageResult result = core::sync_wait(built.flow.execute(token));
  EXPECT_EQ(result.status, core::StageStatus::failed);
  EXPECT_EQ(compositor.renders(), static_cast<std::size_t>(0));
  EXPECT_EQ(probe->render_count(), static_cast<std::size_t>(0));
}
