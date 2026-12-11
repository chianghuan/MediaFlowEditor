// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <cstddef>
#include <cstdint>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "mediaflow/platform/macos/cocoa_surface.hpp"
#include "mediaflow/platform/macos/cocoa_window.hpp"
#include "mediaflow/platform/macos/coreaudio_output.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::ErrorCode;
using mediaflow::core::FrameRef;
using mediaflow::core::VideoToken;
using mediaflow::hal::AudioOutputConfig;
using mediaflow::hal::GpuTexture;
using mediaflow::hal::PixelFormat;
using mediaflow::hal::TextureDescriptor;
using mediaflow::hal::TextureKind;
using mediaflow::platform::common::DesktopGpuContext;
using mediaflow::platform::macos::DesktopAudioOutput;
using mediaflow::platform::macos::DesktopPresenter;
using mediaflow::platform::macos::DesktopSurfaceConfig;
using mediaflow::platform::macos::DesktopVideoSurface;
using mediaflow::platform::macos::DesktopWindow;
using mediaflow::platform::macos::DesktopWindowConfig;
using mediaflow::platform::macos::ProgressOverlay;
using mediaflow::platform::macos::ScrubPhase;

FrameRef make_frame(DesktopGpuContext& context, TextureKind kind,
                    const std::array<std::uint8_t, 4>& bgra) {
  BufferHandle handle =
      context.texture_pool(TextureDescriptor{kind, PixelFormat::bgra8, 1, 1}).acquire();
  if (!handle.valid()) {
    return {};
  }
  auto* texture = handle.as<GpuTexture>();
  auto* pixels = static_cast<std::uint8_t*>(const_cast<void*>(texture->native_texture));
  pixels[0] = bgra[0];
  pixels[1] = bgra[1];
  pixels[2] = bgra[2];
  pixels[3] = bgra[3];
  return FrameRef(std::move(handle));
}

void expect_snapshot_pixel(const DesktopPresenter::Snapshot& snapshot,
                           const std::array<std::uint8_t, 4>& bgra) {
  ASSERT_EQ(snapshot.width, std::uint32_t{1});
  ASSERT_EQ(snapshot.height, std::uint32_t{1});
  ASSERT_EQ(snapshot.bgra.size(), std::size_t{4});
  for (std::size_t index = 0; index < 4; ++index) {
    EXPECT_EQ(snapshot.bgra[index], bgra[index]);
  }
}

}  // namespace

TEST(MacosDesktopPresenter, TwoBufferSwapPublishesFramesInOrder) {
  DesktopWindow window(DesktopWindowConfig{64, 64, "MediaFlow Presenter Test"});
  ASSERT_TRUE(window.create().ok());
  DesktopPresenter presenter(window);
  DesktopGpuContext context;
  VideoToken token;

  FrameRef first = make_frame(context, TextureKind::cpu_buffer, {1, 2, 3, 255});
  FrameRef second = make_frame(context, TextureKind::cpu_buffer, {11, 12, 13, 255});
  FrameRef third = make_frame(context, TextureKind::cpu_buffer, {21, 22, 23, 255});
  ASSERT_TRUE(first.valid());
  ASSERT_TRUE(second.valid());
  ASSERT_TRUE(third.valid());

  ASSERT_TRUE(presenter.present(token, first).ok());
  const DesktopPresenter::Snapshot first_snapshot = presenter.snapshot();
  EXPECT_EQ(first_snapshot.sequence, std::uint64_t{1});
  expect_snapshot_pixel(first_snapshot, {1, 2, 3, 255});

  ASSERT_TRUE(presenter.present(token, second).ok());
  const DesktopPresenter::Snapshot second_snapshot = presenter.snapshot();
  EXPECT_EQ(second_snapshot.sequence, std::uint64_t{2});
  expect_snapshot_pixel(second_snapshot, {11, 12, 13, 255});
  expect_snapshot_pixel(first_snapshot, {1, 2, 3, 255});

  window.close();
  EXPECT_EQ(window.run_message_loop(), 0);
  EXPECT_FALSE(window.is_open());
  EXPECT_EQ(presenter.present(token, third).error(), ErrorCode::shutting_down);
  EXPECT_EQ(presenter.snapshot().sequence, std::uint64_t{2});
}

TEST(MacosDesktopPresenter, NonCpuPayloadIsRejected) {
  DesktopWindow window(DesktopWindowConfig{64, 64, "MediaFlow Presenter Reject Test"});
  DesktopPresenter presenter(window);
  DesktopGpuContext context;
  VideoToken token;
  FrameRef native = make_frame(context, TextureKind::native_texture, {1, 2, 3, 255});
  ASSERT_TRUE(native.valid());

  EXPECT_EQ(presenter.present(token, native).error(), ErrorCode::unsupported_format);
}

TEST(MacosDesktopAudioOutput, RejectsInvalidConfigAndNotReadyStart) {
  DesktopAudioOutput audio;
  EXPECT_EQ(audio.start(nullptr, nullptr).error(), ErrorCode::not_ready);

  AudioOutputConfig invalid_rate{0, 2};
  EXPECT_EQ(audio.open(invalid_rate).error(), ErrorCode::invalid_argument);

  AudioOutputConfig invalid_channels{48000, 0};
  EXPECT_EQ(audio.open(invalid_channels).error(), ErrorCode::invalid_argument);

  audio.stop();
  audio.close();
}

TEST(MacosDesktopWindow, ProgressProviderAndScrubCallbackRegisterSafely) {
  DesktopVideoSurface surface(
      DesktopSurfaceConfig{320, 180, "MediaFlow Scrub Bar Test"});
  surface.set_progress_provider([] { return ProgressOverlay{0.25, "00:01.000 / 00:04.000"}; });
  surface.set_scrub_callback([](ScrubPhase, double) {});

  ASSERT_TRUE(surface.create().ok());
  EXPECT_TRUE(surface.is_open());

  surface.set_progress_provider([] { return ProgressOverlay{0.75, "00:03.000 / 00:04.000"}; });
  surface.set_scrub_callback([](ScrubPhase, double) {});

  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
  EXPECT_FALSE(surface.is_open());
}
