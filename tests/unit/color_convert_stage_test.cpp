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

TEST(ColorConvertStage, ConvertsDisplayP3ToBt709PreservingGrayAndMatchingPrecisePath) {
  // Display P3 源 → BT.709/sRGB 输出：
  // 1. 中性灰（D65 白点）保持不变；
  // 2. 高饱和 P3 偏红像素映射到更窄的 BT.709 色域时，R 增强、G 略降；
  // 3. NV12/YUV420P 整数+LUT 快路径与 YUV444P double 精确路径误差 <= 2 LSB。
  hal::ColorInfo p3_color{hal::ColorPrimaries::display_p3, hal::TransferFunction::srgb,
                          hal::MatrixCoefficients::bt709, hal::ColorRange::full,
                          hal::BitDepth::bit8};
  const VideoFrameFormat yuv420_in = format_of(PixelLayout::yuv420p, 4, 2, p3_color);
  const VideoFrameFormat yuv444_in = format_of(PixelLayout::yuv444p, 4, 2, p3_color);

  // 左半 2x2 中性灰 (Y=128, U=128, V=128)；右半 2x2 P3 饱和暖红 (Y=110, U=96, V=200)。
  core::FrameBufferPool pool420(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(yuv420_in)));
  core::FrameBufferPool pool444(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(yuv444_in)));

  auto fill_yuv420 = [&]() {
    core::BufferHandle h = pool420.acquire();
    auto* d = static_cast<std::uint8_t*>(h.data());
    const std::size_t u_off = mediaflow::pipeline::plane_offset(yuv420_in, 1);
    const std::size_t v_off = mediaflow::pipeline::plane_offset(yuv420_in, 2);
    for (std::size_t y = 0; y < 2; ++y) {
      d[y * 4 + 0] = 128;
      d[y * 4 + 1] = 128;
      d[y * 4 + 2] = 110;
      d[y * 4 + 3] = 110;
    }
    d[u_off + 0] = 128;
    d[v_off + 0] = 128;
    d[u_off + 1] = 96;
    d[v_off + 1] = 200;
    return core::FrameRef(std::move(h));
  };

  auto fill_yuv444 = [&]() {
    core::BufferHandle h = pool444.acquire();
    auto* d = static_cast<std::uint8_t*>(h.data());
    const std::size_t u_off = mediaflow::pipeline::plane_offset(yuv444_in, 1);
    const std::size_t v_off = mediaflow::pipeline::plane_offset(yuv444_in, 2);
    for (std::size_t y = 0; y < 2; ++y) {
      for (std::size_t x = 0; x < 4; ++x) {
        const bool right = x >= 2;
        d[y * 4 + x] = right ? 110 : 128;
        d[u_off + y * 4 + x] = right ? 96 : 128;
        d[v_off + y * 4 + x] = right ? 200 : 128;
      }
    }
    return core::FrameRef(std::move(h));
  };

  auto make_cfg = [](const VideoFrameFormat& in, hal::ColorPrimaries out_primaries) {
    ColorConvertConfig cfg;
    cfg.input = in;
    cfg.output = format_of(PixelLayout::bgra8, in.width, in.height,
                           hal::ColorInfo{out_primaries, hal::TransferFunction::srgb,
                                          hal::MatrixCoefficients::identity,
                                          hal::ColorRange::full, hal::BitDepth::bit8});
    return cfg;
  };

  const ConvertRun fast_p3 = run_convert(make_cfg(yuv420_in, hal::ColorPrimaries::bt709),
                                         fill_yuv420());
  const ConvertRun precise_p3 = run_convert(make_cfg(yuv444_in, hal::ColorPrimaries::bt709),
                                            fill_yuv444());
  // 对照组：不做色域变换（同为 display_p3）。
  const ConvertRun identity_p3 = run_convert(make_cfg(yuv420_in, hal::ColorPrimaries::display_p3),
                                             fill_yuv420());

  ASSERT_EQ(fast_p3.status, core::StageStatus::ok);
  ASSERT_EQ(precise_p3.status, core::StageStatus::ok);
  ASSERT_EQ(identity_p3.status, core::StageStatus::ok);

  // 左半中性灰：R=G=B≈128，D65 白点不变。
  EXPECT_NEAR(pixel(fast_p3, 0), 128, 2);
  EXPECT_NEAR(pixel(fast_p3, 1), 128, 2);
  EXPECT_NEAR(pixel(fast_p3, 2), 128, 2);

  // 右半饱和暖红（像素索引 2，BGRA 布局：0=B, 1=G, 2=R）：P3→BT.709 应推高 R、压低 G。
  EXPECT_TRUE(pixel(fast_p3, 2 * 4 + 2) > pixel(identity_p3, 2 * 4 + 2));
  EXPECT_TRUE(pixel(fast_p3, 2 * 4 + 1) <= pixel(identity_p3, 2 * 4 + 1));

  // 快路径（SIMD + LUT）与精确 double 路径逐像素一致（误差 <= 2 LSB）。
  ASSERT_EQ(fast_p3.bytes.size(), precise_p3.bytes.size());
  for (std::size_t i = 0; i < fast_p3.bytes.size(); ++i) {
    EXPECT_NEAR(pixel(fast_p3, i), pixel(precise_p3, i), 2);
  }
}

TEST(ColorConvertStage, ConvertsBt2020AndBt601PrimariesToBt709OnRgba8) {
  auto run_rgba_primaries = [](hal::ColorPrimaries src_p, std::uint8_t r, std::uint8_t g,
                               std::uint8_t b) {
    const VideoFrameFormat in = format_of(
        PixelLayout::rgba8, 1, 1,
        hal::ColorInfo{src_p, hal::TransferFunction::srgb, hal::MatrixCoefficients::identity,
                       hal::ColorRange::full, hal::BitDepth::bit8});
    core::FrameBufferPool pool(core::byte_buffer_traits(
        mediaflow::pipeline::frame_byte_size(in)));
    core::BufferHandle h = pool.acquire();
    auto* d = static_cast<std::uint8_t*>(h.data());
    d[0] = r;
    d[1] = g;
    d[2] = b;
    d[3] = 255;

    ColorConvertConfig cfg;
    cfg.input = in;
    cfg.output = format_of(PixelLayout::rgba8, 1, 1,
                           hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                          hal::MatrixCoefficients::identity,
                                          hal::ColorRange::full, hal::BitDepth::bit8});
    return run_convert(cfg, core::FrameRef(std::move(h)));
  };

  // BT.2020 偏红 (180, 60, 60) 映射到更窄的 BT.709 时，R 明显拉高。
  const ConvertRun bt2020_red = run_rgba_primaries(hal::ColorPrimaries::bt2020, 180, 60, 60);
  ASSERT_EQ(bt2020_red.status, core::StageStatus::ok);
  EXPECT_TRUE(pixel(bt2020_red, 0) > 195);
  EXPECT_EQ(pixel(bt2020_red, 3), 255);

  // BT.601 偏红 (180, 60, 60) 映射到略宽的 BT.709 时，R 轻微收敛。
  const ConvertRun bt601_red = run_rgba_primaries(hal::ColorPrimaries::bt601, 180, 60, 60);
  ASSERT_EQ(bt601_red.status, core::StageStatus::ok);
  EXPECT_TRUE(pixel(bt601_red, 0) < 180 && pixel(bt601_red, 0) > 165);

  // 中性灰在两个色域下均保持 D65 不变。
  const ConvertRun bt2020_gray = run_rgba_primaries(hal::ColorPrimaries::bt2020, 128, 128, 128);
  const ConvertRun bt601_gray = run_rgba_primaries(hal::ColorPrimaries::bt601, 128, 128, 128);
  EXPECT_NEAR(pixel(bt2020_gray, 0), 128, 1);
  EXPECT_NEAR(pixel(bt601_gray, 0), 128, 1);
}

TEST(ColorConvertStage, FastPathYuv420pFullRangeDoesNotCrushDarkLuma) {
  // Full-range YUV420P：Y=16 必须输出 ~16 而不是被 limited-range 压成 0；Y=240 输出 ~240 而非 255。
  const hal::ColorInfo full_709 = bt709(hal::ColorRange::full);
  const VideoFrameFormat in = format_of(PixelLayout::yuv420p, 4, 2, full_709);
  core::FrameBufferPool pool(core::byte_buffer_traits(
      mediaflow::pipeline::frame_byte_size(in)));
  core::BufferHandle h = pool.acquire();
  ASSERT_TRUE(h.valid());
  auto* d = static_cast<std::uint8_t*>(h.data());
  const std::size_t u_off = mediaflow::pipeline::plane_offset(in, 1);
  const std::size_t v_off = mediaflow::pipeline::plane_offset(in, 2);
  for (std::size_t y = 0; y < 2; ++y) {
    d[y * 4 + 0] = 16;
    d[y * 4 + 1] = 16;
    d[y * 4 + 2] = 240;
    d[y * 4 + 3] = 240;
  }
  d[u_off + 0] = 128;
  d[u_off + 1] = 128;
  d[v_off + 0] = 128;
  d[v_off + 1] = 128;

  ColorConvertConfig cfg = config_for(in, hal::TransferFunction::srgb);
  cfg.output.layout = PixelLayout::bgra8;
  const ConvertRun run = run_convert(cfg, core::FrameRef(std::move(h)));
  ASSERT_EQ(run.status, core::StageStatus::ok);
  EXPECT_NEAR(pixel(run, 0), 16, 2);
  EXPECT_NEAR(pixel(run, 1), 16, 2);
  EXPECT_NEAR(pixel(run, 2), 16, 2);
  EXPECT_NEAR(pixel(run, 2 * 4 + 0), 240, 2);
  EXPECT_NEAR(pixel(run, 2 * 4 + 1), 240, 2);
  EXPECT_NEAR(pixel(run, 2 * 4 + 2), 240, 2);
}
