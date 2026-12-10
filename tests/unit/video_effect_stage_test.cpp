// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/pipeline/video_effect_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::Lut3D;
using mediaflow::pipeline::PixelLayout;
using mediaflow::pipeline::VideoEffectConfig;
using mediaflow::pipeline::VideoEffectParams;
using mediaflow::pipeline::VideoEffectStage;
using mediaflow::pipeline::VideoFrameFormat;

VideoFrameFormat rgb_frame(std::uint32_t width, std::uint32_t height) {
  hal::ColorInfo color;
  color.primaries = hal::ColorPrimaries::bt709;
  color.transfer = hal::TransferFunction::sdr;
  color.matrix = hal::MatrixCoefficients::identity;
  color.range = hal::ColorRange::full;
  color.bit_depth = hal::BitDepth::bit8;

  VideoFrameFormat format;
  format.layout = PixelLayout::rgba8;
  format.width = width;
  format.height = height;
  format.color = color;
  return format;
}

class PixelSourceStage final : public core::VideoStage {
 public:
  PixelSourceStage(core::Executor& executor, VideoFrameFormat format, std::vector<std::uint8_t> bytes,
                   bool missing = false)
      : core::VideoStage("pixel-source", executor),
        format_(format),
        bytes_(std::move(bytes)),
        missing_(missing),
        pool_(core::byte_buffer_traits(mediaflow::pipeline::frame_byte_size(format))) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    if (missing_) {
      co_return core::VideoResult::missing();
    }
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return core::VideoResult::failed(core::StageError::execution_failed);
    }
    auto* data = static_cast<std::uint8_t*>(handle.data());
    for (std::size_t index = 0; index < bytes_.size(); ++index) {
      data[index] = bytes_[index];
    }
    co_return core::VideoResult::success(core::FrameRef(std::move(handle)));
  }

 private:
  VideoFrameFormat format_;
  std::vector<std::uint8_t> bytes_;
  bool missing_;
  core::FrameBufferPool pool_;
};

struct EffectGraph {
  core::VideoFlow flow;
  VideoEffectStage* stage = nullptr;
  bool built = false;
};

EffectGraph build_graph(core::InlineExecutor& executor, const VideoEffectConfig& config,
                        const VideoEffectParams& params, std::vector<std::uint8_t> source,
                        bool missing = false) {
  core::VideoFlowBuilder builder;
  auto& stage_source = builder.add_stage<PixelSourceStage>(executor, config.frame, std::move(source),
                                                           missing);
  auto& effect = builder.add_stage<VideoEffectStage>("effect", executor, config);
  effect.set_params(params);
  const bool wired = builder.connect(stage_source, effect) == core::FlowError::none &&
                     builder.set_output(effect) == core::FlowError::none;
  core::VideoFlowBuildResult built = builder.build();

  EffectGraph graph;
  graph.built = wired && built.ok();
  if (graph.built) {
    graph.flow = std::move(built.flow);
    graph.stage = &effect;
  }
  return graph;
}

struct EffectRun {
  core::StageStatus status = core::StageStatus::missing;
  std::vector<std::uint8_t> bytes;
};

EffectRun run_once(EffectGraph& graph, std::uint64_t id) {
  core::VideoToken token;
  token.context.id = id;
  const core::VideoResult result = core::sync_wait(graph.flow.execute(token));
  EffectRun run;
  run.status = result.status;
  if (result.frame.valid()) {
    const auto* bytes = static_cast<const std::uint8_t*>(result.frame.payload());
    run.bytes.assign(bytes, bytes + result.frame.size());
  }
  return run;
}

VideoEffectConfig test_config() {
  VideoEffectConfig config;
  config.frame = rgb_frame(2, 1);
  return config;
}

std::vector<std::uint8_t> test_source() { return {10, 200, 30, 255, 100, 50, 25, 128}; }

std::shared_ptr<const Lut3D> invert_lut() {
  auto lut = std::make_shared<Lut3D>();
  lut->size = 2;
  lut->rgb.resize(2 * 2 * 2 * 3);
  for (std::uint32_t r = 0; r < 2; ++r) {
    for (std::uint32_t g = 0; g < 2; ++g) {
      for (std::uint32_t b = 0; b < 2; ++b) {
        const std::size_t entry =
            (static_cast<std::size_t>(r) +
             static_cast<std::size_t>(g) * 2U + static_cast<std::size_t>(b) * 4U) *
            3U;
        lut->rgb[entry + 0] = static_cast<std::uint8_t>(255U - r * 255U);
        lut->rgb[entry + 1] = static_cast<std::uint8_t>(255U - g * 255U);
        lut->rgb[entry + 2] = static_cast<std::uint8_t>(255U - b * 255U);
      }
    }
  }
  return lut;
}

}  // namespace

TEST(VideoEffectStage, AppliesOpacityToAlphaOnly) {
  core::InlineExecutor executor;
  VideoEffectParams params;
  params.opacity = 0.5;
  EffectGraph graph = build_graph(executor, test_config(), params, test_source());
  ASSERT_TRUE(graph.built);

  const EffectRun run = run_once(graph, 1);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(8));
  EXPECT_EQ(run.bytes[0], 10);
  EXPECT_EQ(run.bytes[1], 200);
  EXPECT_EQ(run.bytes[2], 30);
  EXPECT_EQ(run.bytes[3], 128);
  EXPECT_EQ(run.bytes[7], 64);
}

TEST(VideoEffectStage, AppliesThreeDimensionalLut) {
  core::InlineExecutor executor;
  VideoEffectParams params;
  params.lut = invert_lut();
  EffectGraph graph = build_graph(executor, test_config(), params, test_source());
  ASSERT_TRUE(graph.built);

  const EffectRun run = run_once(graph, 1);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  // (10, 200, 30) 三个通道分别落到 LUT 的 0/1/0 索引 → (255, 0, 255)。
  EXPECT_EQ(run.bytes[0], 255);
  EXPECT_EQ(run.bytes[1], 0);
  EXPECT_EQ(run.bytes[2], 255);
  // (100, 50, 25) → (255, 255, 255)。
  EXPECT_EQ(run.bytes[4], 255);
  EXPECT_EQ(run.bytes[5], 255);
  EXPECT_EQ(run.bytes[6], 255);
  EXPECT_EQ(run.bytes[3], 255);
}

TEST(VideoEffectStage, ReplaysIdenticalFramesAcrossParameterChanges) {
  core::InlineExecutor executor;
  VideoEffectParams params;
  params.opacity = 0.5;
  params.lut = invert_lut();
  EffectGraph graph = build_graph(executor, test_config(), params, test_source());
  ASSERT_TRUE(graph.built);

  const EffectRun baseline = run_once(graph, 1);
  ASSERT_EQ(baseline.status, core::StageStatus::ok);

  // 同一参数轨迹重复执行：字节完全一致。
  const EffectRun repeated = run_once(graph, 2);
  ASSERT_EQ(repeated.status, core::StageStatus::ok);
  EXPECT_TRUE(repeated.bytes == baseline.bytes);

  // 参数变更产生不同帧。
  VideoEffectParams changed;
  changed.opacity = 0.25;
  graph.stage->set_params(changed);
  const EffectRun changed_run = run_once(graph, 3);
  ASSERT_EQ(changed_run.status, core::StageStatus::ok);
  EXPECT_FALSE(changed_run.bytes == baseline.bytes);

  // 参数回退后重放，输出与基线一致（无残留状态）。
  graph.stage->set_params(params);
  const EffectRun replayed = run_once(graph, 4);
  ASSERT_EQ(replayed.status, core::StageStatus::ok);
  EXPECT_TRUE(replayed.bytes == baseline.bytes);
}

TEST(VideoEffectStage, RejectsInvalidParameters) {
  core::InlineExecutor executor;
  VideoEffectParams params;
  params.opacity = 1.5;
  EffectGraph graph = build_graph(executor, test_config(), params, test_source());
  ASSERT_TRUE(graph.built);
  EXPECT_EQ(run_once(graph, 1).status, core::StageStatus::failed);

  params.opacity = 1.0;
  auto malformed = std::make_shared<Lut3D>();
  malformed->size = 2;  // 表长缺失
  params.lut = std::move(malformed);
  graph.stage->set_params(params);
  EXPECT_EQ(run_once(graph, 2).status, core::StageStatus::failed);
}

TEST(VideoEffectStage, PropagatesMissingInput) {
  core::InlineExecutor executor;
  VideoEffectParams params;
  EffectGraph graph = build_graph(executor, test_config(), params, {}, true);
  ASSERT_TRUE(graph.built);
  EXPECT_EQ(run_once(graph, 1).status, core::StageStatus::missing);
}
