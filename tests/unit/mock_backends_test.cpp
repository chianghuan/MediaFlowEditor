// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/mock/mock_backends.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::Backend;
using mediaflow::core::BackendKind;
using mediaflow::core::BackendRegistry;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FrameBufferPool;
using mediaflow::core::FrameRef;
using mediaflow::core::VideoToken;
using mediaflow::hal::AudioOutputConfig;
using mediaflow::hal::EncodedPacket;
using mediaflow::hal::IAudioOutput;
using mediaflow::hal::IVideoDecoder;
using mediaflow::hal::IVideoEncoder;
using mediaflow::hal::IRenderer;
using mediaflow::hal::MockBackendAdapter;
using mediaflow::hal::PixelFormat;
using mediaflow::hal::RenderLayer;
using mediaflow::hal::RenderRequest;
using mediaflow::hal::RenderResult;
using mediaflow::hal::RendererConfig;
using mediaflow::hal::StreamKind;
using mediaflow::hal::TextureDescriptor;
using mediaflow::hal::TextureKind;
using mediaflow::hal::VideoEncoderConfig;
using mediaflow::hal::register_mock_backends;

VideoToken make_token() {
  VideoToken token;
  token.context.id = 1;
  token.context.epoch = 3;
  token.timeline_ts = std::chrono::milliseconds(33);
  return token;
}

void fill_silence(void* /*user*/, std::span<float> out) {
  for (float& sample : out) sample = 0.0F;
}

template <class Interface>
Interface& unwrap(Backend& backend) {
  return static_cast<MockBackendAdapter<Interface>&>(backend).backend();
}

}  // namespace

TEST(MockBackends, RegistersAllKindsAndRejectsDuplicate) {
  BackendRegistry registry;
  ASSERT_TRUE(register_mock_backends(registry).ok());

  EXPECT_TRUE(registry.supports(BackendKind::decoder, "mock"));
  EXPECT_TRUE(registry.supports(BackendKind::renderer, "mock"));
  EXPECT_TRUE(registry.supports(BackendKind::encoder, "mock"));
  EXPECT_TRUE(registry.supports(BackendKind::audio_device, "mock"));

  EXPECT_EQ(register_mock_backends(registry).error(), ErrorCode::duplicate_registration);

  for (const BackendKind kind : {BackendKind::decoder, BackendKind::renderer,
                                 BackendKind::encoder, BackendKind::audio_device}) {
    const auto available = registry.available(kind);
    ASSERT_EQ(available.size(), static_cast<std::size_t>(1));
    EXPECT_EQ(available[0].name, "mock");
  }
}

TEST(MockBackends, CreateDecoderThroughFactory) {
  BackendRegistry registry;
  ASSERT_TRUE(register_mock_backends(registry).ok());

  Expected<std::unique_ptr<Backend>> created = registry.create(BackendKind::decoder, "mock");
  ASSERT_TRUE(created.has_value());
  EXPECT_EQ(created.value()->kind(), BackendKind::decoder);
  EXPECT_EQ(created.value()->name(), std::string_view("mock"));

  IVideoDecoder& decoder = unwrap<IVideoDecoder>(*created.value());
  EXPECT_EQ(decoder.query_capabilities().codec, std::string_view("h264"));

  mediaflow::hal::DecoderConfig config;
  config.width = 640;
  config.height = 360;
  ASSERT_TRUE(decoder.configure(config).ok());

  const std::vector<std::uint8_t> sample{0x00, 0x00, 0x01, 0x67};
  EncodedPacket packet;
  packet.data = sample;
  packet.pts = std::chrono::milliseconds(0);
  packet.is_key_frame = true;
  ASSERT_TRUE(decoder.submit_packet(packet).ok());

  auto decoded = mediaflow::core::sync_wait(decoder.retrieve(make_token()));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(decoded.value().frame.valid());
}

TEST(MockBackends, CreateEncoderThroughFactory) {
  BackendRegistry registry;
  ASSERT_TRUE(register_mock_backends(registry).ok());

  Expected<std::unique_ptr<Backend>> created = registry.create(BackendKind::encoder, "mock");
  ASSERT_TRUE(created.has_value());

  IVideoEncoder& encoder = unwrap<IVideoEncoder>(*created.value());
  VideoEncoderConfig config;
  config.width = 640;
  config.height = 360;
  config.fps_numerator = 30;
  config.fps_denominator = 1;
  ASSERT_TRUE(encoder.configure(config).ok());

  FrameBufferPool pool(mediaflow::core::byte_buffer_traits(16));
  FrameRef frame(pool.acquire());
  ASSERT_TRUE(encoder.submit_frame(frame, std::chrono::milliseconds(0)).ok());

  Expected<EncodedPacket> packet =
      mediaflow::core::sync_wait(encoder.retrieve_packet());
  ASSERT_TRUE(packet.has_value());
  EXPECT_EQ(packet.value().kind, StreamKind::video);
  EXPECT_EQ(encoder.stream_params().width, static_cast<std::uint32_t>(640));
}

TEST(MockBackends, CreateRendererAndAudioDeviceThroughFactory) {
  BackendRegistry registry;
  ASSERT_TRUE(register_mock_backends(registry).ok());

  Expected<std::unique_ptr<Backend>> renderer_backend = registry.create(BackendKind::renderer, "mock");
  ASSERT_TRUE(renderer_backend.has_value());
  IRenderer& renderer = unwrap<IRenderer>(*renderer_backend.value());

  RendererConfig renderer_config;
  renderer_config.output =
      TextureDescriptor{TextureKind::native_texture, PixelFormat::rgba8, 320, 180};
  ASSERT_TRUE(renderer.compositor_renderer()->configure(renderer_config).ok());

  std::vector<RenderLayer> layers(1);
  RenderRequest request;
  request.layers = layers;
  request.pts = std::chrono::milliseconds(33);
  Expected<RenderResult> result =
      mediaflow::core::sync_wait(renderer.compositor_renderer()->render(request, make_token()));
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result.value().frame.valid());

  Expected<std::unique_ptr<Backend>> device_backend =
      registry.create(BackendKind::audio_device, "mock");
  ASSERT_TRUE(device_backend.has_value());
  IAudioOutput& device = unwrap<IAudioOutput>(*device_backend.value());

  ASSERT_TRUE(device.open(AudioOutputConfig{48000, 2}).ok());
  EXPECT_EQ(device.format().sample_rate, static_cast<std::uint32_t>(48000));
  ASSERT_TRUE(device.start(&fill_silence, nullptr).ok());
  EXPECT_TRUE(device.device_latency() > std::chrono::nanoseconds(0));
  device.stop();
  device.close();
}
