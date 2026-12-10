// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/mock/mock_audio_output.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Status;
using mediaflow::hal::AudioOutputConfig;
using mediaflow::hal::MockAudioOutput;

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::uint32_t kChannels = 2;

AudioOutputConfig make_config() {
  AudioOutputConfig config;
  config.sample_rate = kSampleRate;
  config.channel_count = kChannels;
  return config;
}

bool is_nan(float value) { return std::isnan(value); }

// 正常回调：整段写入同一电平，履行「一次调用填满整段」的契约。
void fill_constant(void* user, std::span<float> out) {
  const float level = *static_cast<const float*>(user);
  for (float& sample : out) sample = level;
}

// 欠载回调：模拟上游没有数据，由调用方在回调内填静音（设备不做补偿）。
struct StarvedState {
  bool starved = true;
  float level = 0.5F;
};

void fill_starved(void* user, std::span<float> out) {
  auto* state = static_cast<StarvedState*>(user);
  for (float& sample : out) sample = state->starved ? 0.0F : state->level;
}

// 违约回调：只写了左声道，右声道保持设备预填的未填写标记。
void fill_left_only(void* /*user*/, std::span<float> out) {
  for (std::size_t i = 0; i < out.size(); i += kChannels) out[i] = 1.0F;
}

void open_device(MockAudioOutput& device) { ASSERT_TRUE(device.open(make_config()).ok()); }

}  // namespace

TEST(AudioOutput, OpenReportsFormatAndLatency) {
  MockAudioOutput device(std::chrono::milliseconds(12));
  EXPECT_TRUE(device.open(make_config()).ok());

  const AudioOutputConfig reported = device.format();
  EXPECT_EQ(reported.sample_rate, kSampleRate);
  EXPECT_EQ(reported.channel_count, kChannels);
  EXPECT_EQ(device.device_latency(), std::chrono::milliseconds(12));
  EXPECT_FALSE(device.running());
}

TEST(AudioOutput, OpenRejectsInvalidConfig) {
  MockAudioOutput device;

  AudioOutputConfig bad = make_config();
  bad.sample_rate = 0;
  EXPECT_EQ(device.open(bad).error(), ErrorCode::invalid_argument);

  bad = make_config();
  bad.channel_count = 0;
  EXPECT_EQ(device.open(bad).error(), ErrorCode::invalid_argument);

  // 已在打开状态时重复 open 属于调用方违约。
  EXPECT_TRUE(device.open(make_config()).ok());
  EXPECT_EQ(device.open(make_config()).error(), ErrorCode::invalid_argument);
}

TEST(AudioOutput, StartRequiresOpenAndCallback) {
  MockAudioOutput device;
  float level = 0.25F;

  EXPECT_EQ(device.start(fill_constant, &level).error(), ErrorCode::not_ready);

  ASSERT_TRUE(device.open(make_config()).ok());
  EXPECT_EQ(device.start(nullptr, &level).error(), ErrorCode::invalid_argument);
  EXPECT_TRUE(device.start(fill_constant, &level).ok());
  EXPECT_EQ(device.start(fill_constant, &level).error(), ErrorCode::invalid_argument);
}

TEST(AudioOutput, PullInvokesCallbackForWholeQuantum) {
  MockAudioOutput device;
  open_device(device);
  float level = 0.25F;
  ASSERT_TRUE(device.start(fill_constant, &level).ok());

  constexpr std::size_t kFrames = 256;
  std::vector<float> quantum(kFrames * kChannels, 0.0F);
  const std::size_t unfilled = device.pull(quantum);

  EXPECT_EQ(unfilled, static_cast<std::size_t>(0));
  EXPECT_EQ(device.pull_count(), static_cast<std::size_t>(1));
  for (float sample : quantum) EXPECT_EQ(sample, 0.25F);
}

TEST(AudioOutput, StarvedCallbackFillsSilence) {
  MockAudioOutput device;
  open_device(device);
  StarvedState state;
  ASSERT_TRUE(device.start(fill_starved, &state).ok());

  std::vector<float> quantum(128 * kChannels, 1.0F);
  const std::size_t unfilled = device.pull(quantum);

  // 欠载由调用方填静音：整段仍被填写，设备不做补偿。
  EXPECT_EQ(unfilled, static_cast<std::size_t>(0));
  for (float sample : quantum) EXPECT_EQ(sample, 0.0F);
}

TEST(AudioOutput, CallbackMustFillWholeQuantum) {
  MockAudioOutput device;
  open_device(device);
  ASSERT_TRUE(device.start(fill_left_only, nullptr).ok());

  std::vector<float> quantum(64 * kChannels, 0.0F);
  const std::size_t unfilled = device.pull(quantum);

  // 只写了左声道，右声道 64 个样本仍未被填写。
  EXPECT_EQ(unfilled, static_cast<std::size_t>(64));
  EXPECT_EQ(quantum[0], 1.0F);
  EXPECT_TRUE(is_nan(quantum[1]));
  EXPECT_TRUE(is_nan(quantum[3]));
}

TEST(AudioOutput, StopStopsPulling) {
  MockAudioOutput device;
  open_device(device);
  float level = 0.5F;
  ASSERT_TRUE(device.start(fill_constant, &level).ok());

  std::vector<float> first(32 * kChannels, 0.0F);
  EXPECT_EQ(device.pull(first), static_cast<std::size_t>(0));
  EXPECT_EQ(device.pull_count(), static_cast<std::size_t>(1));

  device.stop();
  EXPECT_FALSE(device.running());

  std::vector<float> second(32 * kChannels, 0.0F);
  EXPECT_EQ(device.pull(second), second.size());
  EXPECT_EQ(device.pull_count(), static_cast<std::size_t>(1));
}

TEST(AudioOutput, CloseStopsAndAllowsReopen) {
  MockAudioOutput device;
  open_device(device);
  float level = 0.25F;
  ASSERT_TRUE(device.start(fill_constant, &level).ok());

  device.close();
  EXPECT_FALSE(device.running());
  EXPECT_EQ(device.start(fill_constant, &level).error(), ErrorCode::not_ready);

  AudioOutputConfig other;
  other.sample_rate = 44100;
  other.channel_count = 1;
  EXPECT_TRUE(device.open(other).ok());
  EXPECT_EQ(device.format().sample_rate, static_cast<std::uint32_t>(44100));
  EXPECT_EQ(device.format().channel_count, static_cast<std::uint32_t>(1));
}
