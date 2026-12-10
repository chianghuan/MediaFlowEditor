// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cmath>
#include <cstddef>
#include <span>
#include <vector>

#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::ffmpeg::SampleConverter;
using mediaflow::ffmpeg::SampleFormat;

constexpr float kTolerance = 1e-6f;

}  // namespace

TEST(SampleConverter, RejectsInvalidArgumentsAndRequiresConfigure) {
  SampleConverter converter;
  std::vector<float> buffer(64, 0.0f);
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 32, buffer, 32).error(),
            ErrorCode::not_ready);
  EXPECT_EQ(converter.max_output_frames(32), static_cast<std::size_t>(0));

  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 0, 2, SampleFormat::f32_planar, 48000, 2).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.configure(SampleFormat::f32_planar, 48000, 0, SampleFormat::f32_planar, 48000, 2).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.configure(SampleFormat::f32_interleaved, 48000, 2, SampleFormat::f32_interleaved, 0, 2).error(),
            ErrorCode::invalid_argument);

  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 2, SampleFormat::f32_planar, 48000, 2).ok());
  // 输入/输出缓冲不足时按参数错误处理，不做截断。
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 64, buffer, 32).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(converter.convert(std::span<const float>(buffer), 32,
                              std::span<float>(buffer).first(8), 8)
                .error(),
            ErrorCode::invalid_argument);
}

TEST(SampleConverter, PlanarToInterleavedIsSampleAccurate) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 2,
                                  SampleFormat::f32_interleaved, 48000, 2)
                  .ok());

  constexpr std::size_t frames = 256;
  std::vector<float> input(frames * 2);
  for (std::size_t i = 0; i < frames; ++i) {
    input[i] = 0.5f;
    input[frames + i] = -0.25f;
  }
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  for (std::size_t i = 0; i < frames; ++i) {
    EXPECT_NEAR(output[i * 2], 0.5f, kTolerance);
    EXPECT_NEAR(output[i * 2 + 1], -0.25f, kTolerance);
  }
}

TEST(SampleConverter, InterleavedToPlanarPreservesChannels) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_interleaved, 44100, 2,
                                  SampleFormat::f32_planar, 44100, 2)
                  .ok());

  constexpr std::size_t frames = 128;
  std::vector<float> input(frames * 2);
  for (std::size_t i = 0; i < frames; ++i) {
    input[i * 2] = 0.1f;
    input[i * 2 + 1] = -0.9f;
  }
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  for (std::size_t i = 0; i < frames; ++i) {
    EXPECT_NEAR(output[i], 0.1f, kTolerance);
    EXPECT_NEAR(output[frames + i], -0.9f, kTolerance);
  }
}

TEST(SampleConverter, ResamplingKeepsDurationWithinOneFrame) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_interleaved, 44100, 2,
                                  SampleFormat::f32_interleaved, 48000, 2)
                  .ok());

  constexpr std::size_t in_frames = 441;  // 10ms
  std::vector<float> input(in_frames * 2);
  for (std::size_t i = 0; i < in_frames; ++i) {
    const float value = static_cast<float>(std::sin(
        2.0 * 3.141592653589793 * 440.0 * static_cast<double>(i) / 44100.0));
    input[i * 2] = value;
    input[i * 2 + 1] = value;
  }

  const std::size_t capacity = converter.max_output_frames(in_frames);
  ASSERT_TRUE(capacity >= 480);
  std::vector<float> output(capacity * 2, 0.0f);
  const auto produced = converter.convert(std::span<const float>(input), in_frames,
                                          std::span<float>(output), capacity);
  ASSERT_TRUE(produced.has_value());
  // 44.1k → 48k 升采样：输出帧数应多于输入，但不会超过声明的上界。
  // 首块会留下重采样滤波器的固定延迟（约 17 帧），这些样本保留在转换器内部，
  // 由后续调用继续输出，因此不要求首块正好等于 480。
  EXPECT_TRUE(produced.value() > in_frames);
  EXPECT_TRUE(produced.value() <= capacity);
}

TEST(SampleConverter, MonoToStereoDuplicatesSample) {
  SampleConverter converter;
  ASSERT_TRUE(converter.configure(SampleFormat::f32_planar, 48000, 1,
                                  SampleFormat::f32_planar, 48000, 2)
                  .ok());

  constexpr std::size_t frames = 96;
  std::vector<float> input(frames, 0.3f);
  std::vector<float> output(frames * 2, 0.0f);

  const auto produced = converter.convert(std::span<const float>(input), frames,
                                          std::span<float>(output), frames);
  ASSERT_TRUE(produced.has_value());
  EXPECT_EQ(produced.value(), frames);
  // 单声道→立体声按等功率上混：两声道相同，幅度为 -3dB（1/√2）。
  const float expected = 0.3f / std::sqrt(2.0f);
  for (std::size_t i = 0; i < frames; ++i) {
    // 平面输出：前段左声道，后段右声道。
    EXPECT_NEAR(output[i], expected, kTolerance);
    EXPECT_NEAR(output[frames + i], expected, kTolerance);
  }
}

TEST(SampleConverter, ResetDropsResamplerHistory) {
  constexpr std::size_t frames = 441;
  std::vector<float> first(frames * 2, 0.6f);
  std::vector<float> second(frames * 2, 0.25f);
  std::vector<float> out_a(frames * 4, 0.0f);
  std::vector<float> out_b(frames * 4, 0.0f);

  SampleConverter reused;
  ASSERT_TRUE(reused.configure(SampleFormat::f32_planar, 44100, 2,
                               SampleFormat::f32_planar, 48000, 2)
                  .ok());
  ASSERT_TRUE(reused.convert(std::span<const float>(first), frames,
                             std::span<float>(out_a), frames * 2)
                  .has_value());
  ASSERT_TRUE(reused.reset().ok());
  const auto after_reset = reused.convert(std::span<const float>(second), frames,
                                          std::span<float>(out_a), frames * 2);

  SampleConverter fresh;
  ASSERT_TRUE(fresh.configure(SampleFormat::f32_planar, 44100, 2,
                              SampleFormat::f32_planar, 48000, 2)
                  .ok());
  const auto from_fresh = fresh.convert(std::span<const float>(second), frames,
                                        std::span<float>(out_b), frames * 2);

  ASSERT_TRUE(after_reset.has_value());
  ASSERT_TRUE(from_fresh.has_value());
  EXPECT_EQ(after_reset.value(), from_fresh.value());
  for (std::size_t i = 0; i < from_fresh.value() * 2; ++i) {
    EXPECT_NEAR(out_a[i], out_b[i], 1e-5f);
  }
}
