// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstddef>
#include <cstdint>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/pipeline/color_convert_stage.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;
namespace hal = mediaflow::hal;

using mediaflow::pipeline::ColorConvertConfig;
using mediaflow::pipeline::ColorConvertStage;
using mediaflow::pipeline::PixelLayout;
using mediaflow::pipeline::VideoFrameFormat;

class FrameSourceStage final : public core::VideoStage {
 public:
  FrameSourceStage(core::Executor& executor, core::FrameRef frame)
      : core::VideoStage("frame-source", executor), frame_(std::move(frame)) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    co_return core::VideoResult::success(frame_);
  }

 private:
  core::FrameRef frame_;
};

class MissingStage final : public core::VideoStage {
 public:
  explicit MissingStage(core::Executor& executor) : core::VideoStage("missing", executor) {}

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& /*token*/) override {
    co_return core::VideoResult::missing();
  }
};

hal::ColorInfo bt709(hal::ColorRange range) {
  hal::ColorInfo color;
  color.primaries = hal::ColorPrimaries::bt709;
  color.transfer = hal::TransferFunction::sdr;
  color.matrix = hal::MatrixCoefficients::bt709;
  color.range = range;
  color.bit_depth = hal::BitDepth::bit8;
  return color;
}

VideoFrameFormat format_of(PixelLayout layout, std::uint32_t width, std::uint32_t height,
                           const hal::ColorInfo& color) {
  VideoFrameFormat format;
  format.layout = layout;
  format.width = width;
  format.height = height;
  format.color = color;
  return format;
}

ColorConvertConfig config_for(const VideoFrameFormat& input, hal::TransferFunction output_transfer) {
  ColorConvertConfig config;
  config.input = input;
  config.output = input;
  config.output.layout = PixelLayout::rgba8;
  config.output.color.transfer = output_transfer;
  return config;
}

struct ConvertRun {
  core::StageStatus status = core::StageStatus::missing;
  std::vector<std::uint8_t> bytes;
};

ConvertRun run_convert(const ColorConvertConfig& config, core::FrameRef source) {
  core::InlineExecutor executor;
  core::VideoFlowBuilder builder;
  auto& stage_source = builder.add_stage<FrameSourceStage>(executor, std::move(source));
  auto& convert = builder.add_stage<ColorConvertStage>("color-convert", executor, config);
  EXPECT_EQ(builder.connect(stage_source, convert), core::FlowError::none);
  EXPECT_EQ(builder.set_output(convert), core::FlowError::none);

  core::VideoFlowBuildResult built = builder.build();
  ConvertRun run;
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

ConvertRun run_convert_missing(const ColorConvertConfig& config) {
  core::InlineExecutor executor;
  core::VideoFlowBuilder builder;
  auto& stage_source = builder.add_stage<MissingStage>(executor);
  auto& convert = builder.add_stage<ColorConvertStage>("color-convert", executor, config);
  EXPECT_EQ(builder.connect(stage_source, convert), core::FlowError::none);
  EXPECT_EQ(builder.set_output(convert), core::FlowError::none);

  core::VideoFlowBuildResult built = builder.build();
  ConvertRun run;
  if (!built.ok()) {
    return run;
  }
  core::VideoToken token;
  token.context.epoch = 1;
  const core::VideoResult result = core::sync_wait(built.flow.execute(token));
  run.status = result.status;
  return run;
}

std::uint8_t pixel(const ConvertRun& run, std::size_t index) {
  return run.bytes.at(index);
}

}  // namespace

TEST(ColorConvertStage, MapsKnownColorCardWithinTolerance) {
  // BT.709 limited 的已知色卡：黑、白、纯红、纯蓝（yuv444p，2x2）。
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv444p, 2, 2, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  // Y 平面（4 像素）：黑、白、纯红、纯蓝。
  data[0] = 16;
  data[1] = 235;
  data[2] = 63;
  data[3] = 32;
  // U 平面。
  data[4] = 128;
  data[5] = 128;
  data[6] = 102;
  data[7] = 240;
  // V 平面。
  data[8] = 128;
  data[9] = 128;
  data[10] = 240;
  data[11] = 118;

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::sdr),
                  core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(16));

  // 黑
  EXPECT_NEAR(pixel(run, 0), 0, 4);
  EXPECT_NEAR(pixel(run, 1), 0, 4);
  EXPECT_NEAR(pixel(run, 2), 0, 4);
  EXPECT_EQ(pixel(run, 3), 255);
  // 白
  EXPECT_NEAR(pixel(run, 4), 255, 4);
  EXPECT_NEAR(pixel(run, 5), 255, 4);
  EXPECT_NEAR(pixel(run, 6), 255, 4);
  // 纯红
  EXPECT_NEAR(pixel(run, 8), 255, 4);
  EXPECT_NEAR(pixel(run, 9), 0, 4);
  EXPECT_NEAR(pixel(run, 10), 0, 4);
  // 纯蓝
  EXPECT_NEAR(pixel(run, 12), 0, 4);
  EXPECT_NEAR(pixel(run, 13), 0, 4);
  EXPECT_NEAR(pixel(run, 14), 255, 4);
}

TEST(ColorConvertStage, MapsYuv420pSimdBatchWithinTolerance) {
  // yuv420p 16x2：覆盖 AVX2 每次 8 像素的批量路径（width >= 8）。
  // 全帧同一色度，BT.709 limited 纯红。
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv420p, 16, 2, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  const std::size_t y_size = 16 * 2;
  const std::size_t c_size = 8 * 1;
  for (std::size_t i = 0; i < y_size; ++i) {
    data[i] = 63;
  }
  for (std::size_t i = 0; i < c_size; ++i) {
    data[y_size + i] = 102;              // U
    data[y_size + c_size + i] = 240;     // V
  }

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::sdr),
                  core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(16 * 2 * 4));
  for (std::size_t p = 0; p < 32; ++p) {
    EXPECT_NEAR(pixel(run, p * 4 + 0), 255, 4);
    EXPECT_NEAR(pixel(run, p * 4 + 1), 0, 4);
    EXPECT_NEAR(pixel(run, p * 4 + 2), 0, 4);
    EXPECT_EQ(pixel(run, p * 4 + 3), 255);
  }
}

TEST(ColorConvertStage, MapsFullRangeBlackAndWhite) {
  const hal::ColorInfo color = bt709(hal::ColorRange::full);
  const VideoFrameFormat input = format_of(PixelLayout::yuv444p, 2, 1, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  data[0] = 0;
  data[1] = 255;
  data[2] = 128;
  data[3] = 128;
  data[4] = 128;
  data[5] = 128;

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::sdr),
                  core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(8));
  EXPECT_NEAR(pixel(run, 0), 0, 2);
  EXPECT_NEAR(pixel(run, 1), 0, 2);
  EXPECT_NEAR(pixel(run, 2), 0, 2);
  EXPECT_NEAR(pixel(run, 4), 255, 2);
  EXPECT_NEAR(pixel(run, 5), 255, 2);
  EXPECT_NEAR(pixel(run, 6), 255, 2);
}

TEST(ColorConvertStage, AppliesSrgbEotfForLinearOutput) {
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv444p, 1, 1, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  data[0] = 128;
  data[1] = 128;
  data[2] = 128;

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::linear),
                  core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  // 中灰在显示域约 0.51，线性化后约 0.22；没有做 EOTF 时会是 130 左右。
  EXPECT_NEAR(pixel(run, 0), 57, 3);
  EXPECT_NEAR(pixel(run, 1), 57, 3);
  EXPECT_NEAR(pixel(run, 2), 57, 3);
}

TEST(ColorConvertStage, RejectsHdrOutputTransfer) {
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv444p, 1, 1, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::pq),
                  core::FrameRef(std::move(handle)));
  EXPECT_EQ(run.status, core::StageStatus::failed);
}

TEST(ColorConvertStage, UpsamplesChromaForYuv420p) {
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv420p, 2, 2, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  for (std::size_t index = 0; index < input.width * input.height; ++index) {
    data[index] = 16;
  }
  const std::size_t chroma = mediaflow::pipeline::plane_offset(input, 1);
  data[chroma] = 128;
  data[chroma + mediaflow::pipeline::plane_size(input, 1)] = 128;

  const ConvertRun run =
      run_convert(config_for(input, hal::TransferFunction::sdr),
                  core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(16));
  for (std::size_t index = 0; index < 4; ++index) {
    EXPECT_NEAR(pixel(run, index * 4 + 0), 0, 2);
    EXPECT_NEAR(pixel(run, index * 4 + 1), 0, 2);
    EXPECT_NEAR(pixel(run, index * 4 + 2), 0, 2);
  }
}

TEST(ColorConvertStage, PropagatesMissingInput) {
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv444p, 1, 1, color);
  const ConvertRun run = run_convert_missing(config_for(input, hal::TransferFunction::sdr));
  EXPECT_EQ(run.status, core::StageStatus::missing);
}

TEST(ColorConvertStage, MapsYuv420pToBgra8SimdAndOddTailWithinTolerance) {
  // 35x5：覆盖 NEON(2x16)/AVX2(8) 主循环 + 奇数行尾/列尾标量补齐，以及直接输出 bgra8。
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::yuv420p, 35, 5, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  const std::size_t y_size = mediaflow::pipeline::plane_size(input, 0);
  const std::size_t u_offset = mediaflow::pipeline::plane_offset(input, 1);
  const std::size_t c_size = mediaflow::pipeline::plane_size(input, 1);
  // BT.709 limited 纯红：Y=63, U=102, V=240 → BGRA 应为 (0, 0, 255, 255)
  for (std::size_t i = 0; i < y_size; ++i) {
    data[i] = 63;
  }
  for (std::size_t i = 0; i < c_size; ++i) {
    data[u_offset + i] = 102;
    data[u_offset + c_size + i] = 240;
  }

  ColorConvertConfig config = config_for(input, hal::TransferFunction::sdr);
  config.output.layout = PixelLayout::bgra8;
  const ConvertRun run = run_convert(config, core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(35 * 5 * 4));
  for (std::size_t p = 0; p < 35 * 5; ++p) {
    EXPECT_NEAR(pixel(run, p * 4 + 0), 0, 4);    // B
    EXPECT_NEAR(pixel(run, p * 4 + 1), 0, 4);    // G
    EXPECT_NEAR(pixel(run, p * 4 + 2), 255, 4);  // R
    EXPECT_EQ(pixel(run, p * 4 + 3), 255);       // A
  }
}

TEST(ColorConvertStage, MapsNv12ToBgra8SimdWithinTolerance) {
  // 34x4 NV12：覆盖交错 UV 平面（vld2_u8 / shuffle）→ bgra8，BT.709 limited 纯蓝。
  const hal::ColorInfo color = bt709(hal::ColorRange::limited);
  const VideoFrameFormat input = format_of(PixelLayout::nv12, 34, 4, color);

  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(input)));
  core::BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  auto* data = static_cast<std::uint8_t*>(handle.data());
  const std::size_t y_size = mediaflow::pipeline::plane_size(input, 0);
  const std::size_t uv_offset = mediaflow::pipeline::plane_offset(input, 1);
  const std::size_t uv_size = mediaflow::pipeline::plane_size(input, 1);
  for (std::size_t i = 0; i < y_size; ++i) {
    data[i] = 32;
  }
  for (std::size_t i = 0; i + 1 < uv_size; i += 2) {
    data[uv_offset + i] = 240;      // U
    data[uv_offset + i + 1] = 118;  // V
  }

  ColorConvertConfig config = config_for(input, hal::TransferFunction::sdr);
  config.output.layout = PixelLayout::bgra8;
  const ConvertRun run = run_convert(config, core::FrameRef(std::move(handle)));

  ASSERT_EQ(run.status, core::StageStatus::ok);
  ASSERT_EQ(run.bytes.size(), static_cast<std::size_t>(34 * 4 * 4));
  for (std::size_t p = 0; p < 34 * 4; ++p) {
    EXPECT_NEAR(pixel(run, p * 4 + 0), 255, 4);  // B
    EXPECT_NEAR(pixel(run, p * 4 + 1), 0, 4);    // G
    EXPECT_NEAR(pixel(run, p * 4 + 2), 0, 4);    // R
    EXPECT_EQ(pixel(run, p * 4 + 3), 255);       // A
  }
}
