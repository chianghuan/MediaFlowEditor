// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/mock/mock_audio_effect.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::hal::AudioEffectConfig;
using mediaflow::hal::MockAudioEffect;

AudioEffectConfig make_config(std::uint32_t channels = 1, std::uint32_t sample_rate = 48000,
                              std::uint32_t max_frames = 1024) {
  AudioEffectConfig config;
  config.sample_rate = sample_rate;
  config.channel_count = channels;
  config.max_frames = max_frames;
  return config;
}

}  // namespace

TEST(AudioEffect, PassThroughReportsZeroLatency) {
  MockAudioEffect effect(/*delay_frames=*/0);
  ASSERT_TRUE(effect.configure(make_config()).ok());

  EXPECT_EQ(effect.latency(), std::chrono::nanoseconds{0});

  std::vector<float> samples{0.1F, 0.2F, 0.3F, 0.4F};
  const std::vector<float> original = samples;
  ASSERT_TRUE(effect.process(samples, samples.size()).ok());
  for (std::size_t i = 0; i < samples.size(); ++i) EXPECT_EQ(samples[i], original[i]);
}

TEST(AudioEffect, DelayReportsLatencyInTime) {
  MockAudioEffect effect(/*delay_frames=*/48);
  ASSERT_TRUE(effect.configure(make_config(/*channels=*/2, /*sample_rate=*/48000)).ok());
  // 48 帧 @48kHz = 1ms
  EXPECT_EQ(effect.latency(), std::chrono::microseconds(1000));

  // 同一延迟帧数在 96kHz 下为 0.5ms：延迟以时间上报，调用方无需自行换算。
  ASSERT_TRUE(effect.configure(make_config(/*channels=*/2, /*sample_rate=*/96000)).ok());
  EXPECT_EQ(effect.latency(), std::chrono::microseconds(500));
}

TEST(AudioEffect, DelayShiftsImpulseByFrames) {
  constexpr std::uint32_t kDelayFrames = 4;
  MockAudioEffect effect(kDelayFrames);
  ASSERT_TRUE(effect.configure(make_config()).ok());

  std::vector<float> samples(8, 0.0F);
  samples[0] = 1.0F;
  ASSERT_TRUE(effect.process(samples, samples.size()).ok());

  EXPECT_EQ(samples[0], 0.0F);
  EXPECT_EQ(samples[1], 0.0F);
  EXPECT_EQ(samples[2], 0.0F);
  EXPECT_EQ(samples[3], 0.0F);
  EXPECT_EQ(samples[4], 1.0F);
  EXPECT_EQ(samples[5], 0.0F);
}

TEST(AudioEffect, DelayIsPerChannel) {
  MockAudioEffect effect(/*delay_frames=*/2);
  ASSERT_TRUE(effect.configure(make_config(/*channels=*/2)).ok());

  constexpr std::size_t kFrames = 4;
  // 平面布局：左声道 4 帧，随后右声道 4 帧；只在左声道第 0 帧给脉冲。
  std::vector<float> planar(kFrames * 2, 0.0F);
  planar[0] = 1.0F;

  ASSERT_TRUE(effect.process(planar, kFrames).ok());

  EXPECT_EQ(planar[2], 1.0F);               // 左声道延迟 2 帧
  EXPECT_EQ(planar[kFrames + 2], 0.0F);     // 右声道不受左声道影响
}

TEST(AudioEffect, ResetClearsDelayHistory) {
  MockAudioEffect effect(/*delay_frames=*/2);
  ASSERT_TRUE(effect.configure(make_config()).ok());

  std::vector<float> samples{1.0F, 0.0F, 0.0F, 0.0F};
  ASSERT_TRUE(effect.process(samples, samples.size()).ok());
  EXPECT_EQ(samples[2], 1.0F);

  effect.reset();

  std::vector<float> after_reset(4, 0.0F);
  ASSERT_TRUE(effect.process(after_reset, after_reset.size()).ok());
  for (float sample : after_reset) EXPECT_EQ(sample, 0.0F);
}

TEST(AudioEffect, ProcessRequiresConfigure) {
  MockAudioEffect effect(/*delay_frames=*/1);
  std::vector<float> samples(4, 0.0F);
  EXPECT_EQ(effect.process(samples, samples.size()).error(), ErrorCode::not_ready);
}

TEST(AudioEffect, ConfigureRejectsInvalidConfig) {
  MockAudioEffect effect;
  EXPECT_EQ(effect.configure(make_config(/*channels=*/1, /*sample_rate=*/0)).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(effect.configure(make_config(/*channels=*/0)).error(), ErrorCode::invalid_argument);
  EXPECT_EQ(effect.configure(make_config(/*channels=*/1, /*sample_rate=*/48000, /*max_frames=*/0))
                .error(),
            ErrorCode::invalid_argument);
}

TEST(AudioEffect, ProcessRejectsOversizeFrames) {
  MockAudioEffect effect(/*delay_frames=*/1);
  ASSERT_TRUE(effect.configure(make_config(/*channels=*/1, /*sample_rate=*/48000,
                                           /*max_frames=*/16))
                  .ok());

  std::vector<float> too_many(17, 0.0F);
  EXPECT_EQ(effect.process(too_many, too_many.size()).error(), ErrorCode::invalid_argument);

  // 缓冲区不足一个声道块。
  std::vector<float> too_small(3, 0.0F);
  EXPECT_EQ(effect.process(too_small, 4).error(), ErrorCode::invalid_argument);
}
