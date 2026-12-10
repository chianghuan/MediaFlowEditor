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
#include "mediaflow/pipeline/transform_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::PixelLayout;
using mediaflow::pipeline::TransformConfig;
using mediaflow::pipeline::TransformStage;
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

// 源帧：逐像素的红色分量作为编号，其余通道写入可区分的值。
class PatternSourceStage final : public core::VideoStage {
 public:
  PatternSourceStage(core::Executor& executor, VideoFrameFormat format)
      : core::VideoStage("pattern-source", executor),
        format_(format),
        pool_(core::byte_buffer_traits(mediaflow::pipeline::frame_byte_size(format))) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return core::VideoResult::failed(core::StageError::execution_failed);
    }
    auto* data = static_cast<std::uint8_t*>(handle.data());
    for (std::uint32_t y = 0; y < format_.height; ++y) {
      for (std::uint32_t x = 0; x < format_.width; ++x) {
        const std::size_t index =
            (static_cast<std::size_t>(y) * format_.width + x) * 4;
        data[index + 0] = static_cast<std::uint8_t>(y * format_.width + x + 1);
        data[index + 1] = static_cast<std::uint8_t>(10 + y * format_.width + x);
        data[index + 2] = 200;
        data[index + 3] = 255;
      }
    }
    co_return core::VideoResult::success(core::FrameRef(std::move(handle)));
  }

 private:
  VideoFrameFormat format_;
  core::FrameBufferPool pool_;
};

struct TransformRun {
  core::StageStatus status = core::StageStatus::missing;
  std::vector<std::uint8_t> bytes;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

TransformRun run_transform(const TransformConfig& config) {
  core::InlineExecutor executor;
  core::VideoFlowBuilder builder;
  auto& stage_source = builder.add_stage<PatternSourceStage>(executor, config.frame);
  auto& transform = builder.add_stage<TransformStage>("transform", executor, config);
  EXPECT_EQ(builder.connect(stage_source, transform), core::FlowError::none);
  EXPECT_EQ(builder.set_output(transform), core::FlowError::none);

  core::VideoFlowBuildResult built = builder.build();
  TransformRun run;
  run.width = config.output_width();
  run.height = config.output_height();
  if (!built.ok()) {
    return run;
  }

  core::VideoToken token;
  token.context.epoch = 1;
  const core::VideoResult result = core::sync_wait(built.flow.execute(token));
  run.status = result.status;
  if (result.frame.valid()) {
    const auto* bytes = static_cast<const std::uint8_t*>(result.frame.payload());
    run.bytes.assign(bytes, bytes + result.frame.size());
  }
  return run;
}

std::uint8_t red_at(const TransformRun& run, std::uint32_t x, std::uint32_t y) {
  return run.bytes.at((static_cast<std::size_t>(y) * run.width + x) * 4);
}

}  // namespace

TEST(TransformStage, FlipsHorizontallyAndVertically) {
  TransformConfig config;
  config.frame = rgb_frame(2, 2);
  config.flip_horizontal = true;

  const TransformRun horizontal = run_transform(config);
  ASSERT_EQ(horizontal.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(horizontal, 0, 0), 2);
  EXPECT_EQ(red_at(horizontal, 1, 0), 1);
  EXPECT_EQ(red_at(horizontal, 0, 1), 4);
  EXPECT_EQ(red_at(horizontal, 1, 1), 3);

  config.flip_horizontal = false;
  config.flip_vertical = true;
  const TransformRun vertical = run_transform(config);
  ASSERT_EQ(vertical.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(vertical, 0, 0), 3);
  EXPECT_EQ(red_at(vertical, 1, 0), 4);
  EXPECT_EQ(red_at(vertical, 0, 1), 1);
  EXPECT_EQ(red_at(vertical, 1, 1), 2);
}

TEST(TransformStage, RotatesSquareClockwise) {
  TransformConfig config;
  config.frame = rgb_frame(2, 2);
  config.rotation_degrees = 90;

  const TransformRun run = run_transform(config);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  // [1 2; 3 4] 顺时针旋转 90° → [3 1; 4 2]
  EXPECT_EQ(red_at(run, 0, 0), 3);
  EXPECT_EQ(red_at(run, 1, 0), 1);
  EXPECT_EQ(red_at(run, 0, 1), 4);
  EXPECT_EQ(red_at(run, 1, 1), 2);

  config.rotation_degrees = 180;
  const TransformRun half = run_transform(config);
  ASSERT_EQ(half.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(half, 0, 0), 4);
  EXPECT_EQ(red_at(half, 1, 0), 3);
  EXPECT_EQ(red_at(half, 0, 1), 2);
  EXPECT_EQ(red_at(half, 1, 1), 1);
}

TEST(TransformStage, RotatesNonSquareClockwise) {
  TransformConfig config;
  config.frame = rgb_frame(2, 3);
  config.rotation_degrees = 90;

  const TransformRun run = run_transform(config);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  EXPECT_EQ(run.width, static_cast<std::uint32_t>(3));
  EXPECT_EQ(run.height, static_cast<std::uint32_t>(2));
  // [1 2; 3 4; 5 6] → [5 3 1; 6 4 2]
  EXPECT_EQ(red_at(run, 0, 0), 5);
  EXPECT_EQ(red_at(run, 1, 0), 3);
  EXPECT_EQ(red_at(run, 2, 0), 1);
  EXPECT_EQ(red_at(run, 0, 1), 6);
  EXPECT_EQ(red_at(run, 1, 1), 4);
  EXPECT_EQ(red_at(run, 2, 1), 2);
}

TEST(TransformStage, ScalesWithNearestNeighbor) {
  TransformConfig config;
  config.frame = rgb_frame(2, 2);
  config.scale_x = 2.0;
  config.scale_y = 2.0;

  const TransformRun run = run_transform(config);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.width, static_cast<std::uint32_t>(4));
  ASSERT_EQ(run.height, static_cast<std::uint32_t>(4));
  EXPECT_EQ(red_at(run, 0, 0), 1);
  EXPECT_EQ(red_at(run, 1, 0), 1);
  EXPECT_EQ(red_at(run, 2, 0), 2);
  EXPECT_EQ(red_at(run, 3, 0), 2);
  EXPECT_EQ(red_at(run, 0, 1), 1);
  EXPECT_EQ(red_at(run, 2, 2), 4);
  EXPECT_EQ(red_at(run, 3, 3), 4);
}

TEST(TransformStage, CropsBeforeScaling) {
  TransformConfig config;
  config.frame = rgb_frame(3, 2);
  config.crop_x = 1;
  config.crop_y = 0;
  config.crop_width = 1;
  config.crop_height = 1;
  config.scale_x = 3.0;
  config.scale_y = 3.0;

  const TransformRun run = run_transform(config);
  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.width, static_cast<std::uint32_t>(3));
  ASSERT_EQ(run.height, static_cast<std::uint32_t>(3));
  // 源编号 (1,0) = 2，放大后整块都是 2。
  for (std::uint32_t y = 0; y < 3; ++y) {
    for (std::uint32_t x = 0; x < 3; ++x) {
      EXPECT_EQ(red_at(run, x, y), 2);
    }
  }
}

TEST(TransformStage, RejectsInvalidGeometry) {
  TransformConfig config;
  config.frame = rgb_frame(2, 2);
  config.rotation_degrees = 45;

  const TransformRun invalid_rotation = run_transform(config);
  EXPECT_EQ(invalid_rotation.status, core::StageStatus::failed);

  config.rotation_degrees = 0;
  config.scale_x = 0.0;
  const TransformRun invalid_scale = run_transform(config);
  EXPECT_EQ(invalid_scale.status, core::StageStatus::failed);

  config.scale_x = 1.0;
  config.crop_x = 3;
  const TransformRun invalid_crop = run_transform(config);
  EXPECT_EQ(invalid_crop.status, core::StageStatus::failed);
}
