// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/pipeline/transition_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::PixelLayout;
using mediaflow::pipeline::TransitionConfig;
using mediaflow::pipeline::TransitionStage;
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

// 逐像素按 base + index * step 填充红色，用于验证混合后的逐像素结果。
class GradientSourceStage final : public core::VideoStage {
 public:
  GradientSourceStage(core::Executor& executor, VideoFrameFormat format, std::uint8_t base,
                      std::uint8_t step)
      : core::VideoStage("gradient-source", executor),
        format_(format),
        base_(base),
        step_(step),
        pool_(core::byte_buffer_traits(mediaflow::pipeline::frame_byte_size(format))) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    core::BufferHandle handle = pool_.acquire();
    if (!handle.valid()) {
      co_return core::VideoResult::failed(core::StageError::execution_failed);
    }
    auto* data = static_cast<std::uint8_t*>(handle.data());
    for (std::uint32_t index = 0; index < format_.width * format_.height; ++index) {
      const std::size_t offset = static_cast<std::size_t>(index) * 4;
      data[offset + 0] = static_cast<std::uint8_t>(base_ + index * step_);
      data[offset + 1] = 0;
      data[offset + 2] = 0;
      data[offset + 3] = 255;
    }
    co_return core::VideoResult::success(core::FrameRef(std::move(handle)));
  }

 private:
  VideoFrameFormat format_;
  std::uint8_t base_;
  std::uint8_t step_;
  core::FrameBufferPool pool_;
};

class MissingStage final : public core::VideoStage {
 public:
  explicit MissingStage(core::Executor& executor) : core::VideoStage("missing", executor) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    co_return core::VideoResult::missing();
  }
};

struct TransitionRun {
  core::StageStatus status = core::StageStatus::missing;
  std::vector<std::uint8_t> bytes;
};

TransitionRun run_transition(const TransitionConfig& config, std::chrono::nanoseconds timestamp,
                             bool missing_a = false) {
  core::InlineExecutor executor;
  core::VideoFlowBuilder builder;

  if (missing_a) {
    auto& missing = builder.add_stage<MissingStage>(executor);
    auto& b = builder.add_stage<GradientSourceStage>(executor, config.frame, 100, 10);
    auto& stage = builder.add_stage<TransitionStage>("transition", executor, config);
    EXPECT_EQ(builder.connect(missing, stage), core::FlowError::none);
    EXPECT_EQ(builder.connect(b, stage), core::FlowError::none);
    EXPECT_EQ(builder.set_output(stage), core::FlowError::none);
  } else {
    auto& a = builder.add_stage<GradientSourceStage>(executor, config.frame, 0, 10);
    auto& b = builder.add_stage<GradientSourceStage>(executor, config.frame, 100, 10);
    auto& stage = builder.add_stage<TransitionStage>("transition", executor, config);
    EXPECT_EQ(builder.connect(a, stage), core::FlowError::none);
    EXPECT_EQ(builder.connect(b, stage), core::FlowError::none);
    EXPECT_EQ(builder.set_output(stage), core::FlowError::none);
  }

  core::VideoFlowBuildResult built = builder.build();
  TransitionRun run;
  if (!built.ok()) {
    return run;
  }
  core::VideoToken token;
  token.context.epoch = 1;
  token.timeline_ts = timestamp;
  const core::VideoResult result = core::sync_wait(built.flow.execute(token));
  run.status = result.status;
  if (result.frame.valid()) {
    const auto* bytes = static_cast<const std::uint8_t*>(result.frame.payload());
    run.bytes.assign(bytes, bytes + result.frame.size());
  }
  return run;
}

std::uint8_t red_at(const TransitionRun& run, std::size_t index) {
  return run.bytes.at(index * 4);
}

}  // namespace

TEST(TransitionStage, HoldsAAndBOutsideTransitionRange) {
  TransitionConfig config;
  config.frame = rgb_frame(2, 1);
  config.start = std::chrono::nanoseconds::zero();
  config.duration = std::chrono::milliseconds(300);

  const TransitionRun before = run_transition(config, std::chrono::nanoseconds(-1));
  ASSERT_EQ(before.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(before, 0), 0);
  EXPECT_EQ(red_at(before, 1), 10);

  const TransitionRun at_start = run_transition(config, std::chrono::nanoseconds::zero());
  ASSERT_EQ(at_start.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(at_start, 0), 0);
  EXPECT_EQ(red_at(at_start, 1), 10);

  const TransitionRun at_end = run_transition(config, std::chrono::milliseconds(300));
  ASSERT_EQ(at_end.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(at_end, 0), 100);
  EXPECT_EQ(red_at(at_end, 1), 110);

  const TransitionRun after = run_transition(config, std::chrono::milliseconds(400));
  ASSERT_EQ(after.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(after, 0), 100);
  EXPECT_EQ(red_at(after, 1), 110);
}

TEST(TransitionStage, MixesLinearlyAndContinuously) {
  TransitionConfig config;
  config.frame = rgb_frame(2, 1);
  config.start = std::chrono::nanoseconds::zero();
  config.duration = std::chrono::milliseconds(300);

  const TransitionRun first = run_transition(config, std::chrono::milliseconds(0));
  const TransitionRun third = run_transition(config, std::chrono::milliseconds(100));
  const TransitionRun half = run_transition(config, std::chrono::milliseconds(150));
  const TransitionRun two_thirds = run_transition(config, std::chrono::milliseconds(200));
  const TransitionRun last = run_transition(config, std::chrono::milliseconds(300));

  ASSERT_EQ(third.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(third, 0), 33);
  EXPECT_EQ(red_at(third, 1), 43);

  ASSERT_EQ(half.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(half, 0), 50);
  EXPECT_EQ(red_at(half, 1), 60);

  ASSERT_EQ(two_thirds.status, core::StageStatus::ok);
  EXPECT_EQ(red_at(two_thirds, 0), 67);
  EXPECT_EQ(red_at(two_thirds, 1), 77);

  // 相邻帧差不超过 100/3 向上取整，且边界与 A/B 完全衔接。
  EXPECT_TRUE(std::abs(static_cast<int>(red_at(third, 0)) -
                       static_cast<int>(red_at(first, 0))) <= 34);
  EXPECT_TRUE(std::abs(static_cast<int>(red_at(half, 0)) -
                       static_cast<int>(red_at(third, 0))) <= 34);
  EXPECT_TRUE(std::abs(static_cast<int>(red_at(two_thirds, 0)) -
                       static_cast<int>(red_at(half, 0))) <= 34);
  EXPECT_TRUE(std::abs(static_cast<int>(red_at(last, 0)) -
                       static_cast<int>(red_at(two_thirds, 0))) <= 34);
  EXPECT_EQ(red_at(first, 0), 0);
  EXPECT_EQ(red_at(last, 0), 100);
}

TEST(TransitionStage, RequiresBothSides) {
  TransitionConfig config;
  config.frame = rgb_frame(2, 1);
  config.start = std::chrono::nanoseconds::zero();
  config.duration = std::chrono::milliseconds(300);

  const TransitionRun run = run_transition(config, std::chrono::milliseconds(150), true);
  EXPECT_EQ(run.status, core::StageStatus::missing);
}
