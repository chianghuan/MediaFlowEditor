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
#include "mediaflow/platform/windows/win32_window.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::ErrorCode;
using mediaflow::core::FrameRef;
using mediaflow::core::VideoToken;
using mediaflow::hal::GpuTexture;
using mediaflow::hal::PixelFormat;
using mediaflow::hal::TextureDescriptor;
using mediaflow::hal::TextureKind;
using mediaflow::platform::common::DesktopGpuContext;
using mediaflow::platform::windows::DesktopPresenter;
using mediaflow::platform::windows::DesktopWindow;
using mediaflow::platform::windows::DesktopWindowConfig;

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

TEST(DesktopPresenter, TwoBufferSwapPublishesFramesInOrder) {
  DesktopWindow window(DesktopWindowConfig{64, 64, L"MediaFlow Presenter Test"});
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

TEST(DesktopPresenter, NonCpuPayloadIsRejected) {
  DesktopWindow window(DesktopWindowConfig{64, 64, L"MediaFlow Presenter Reject Test"});
  DesktopPresenter presenter(window);
  DesktopGpuContext context;
  VideoToken token;
  FrameRef native = make_frame(context, TextureKind::native_texture, {1, 2, 3, 255});
  ASSERT_TRUE(native.valid());

  EXPECT_EQ(presenter.present(token, native).error(), ErrorCode::unsupported_format);
}
