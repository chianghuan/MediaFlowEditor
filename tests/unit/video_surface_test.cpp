// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstdint>

#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/hal/mock/mock_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::FrameRef;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::VideoSurface;
using mediaflow::hal::MockRenderer;

// 假输出面：记录呈现次数与最后一帧尺寸，验证接口可被平台无关实现满足。
class FakeSurface final : public VideoSurface {
 public:
  Status present(const VideoToken&, const FrameRef& frame) override {
    ++presented_;
    last_valid_ = frame.valid();
    last_bytes_ = frame.size();
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{viewport_width_, viewport_height_}; }

  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }

  void on_pipeline_destroy() noexcept override { ++destroyed_; }

  std::size_t presented() const noexcept { return presented_; }
  std::size_t destroyed() const noexcept { return destroyed_; }
  bool last_valid() const noexcept { return last_valid_; }
  std::size_t last_bytes() const noexcept { return last_bytes_; }

  void set_viewport(std::uint32_t width, std::uint32_t height) noexcept {
    viewport_width_ = width;
    viewport_height_ = height;
  }

 private:
  MockRenderer renderer_;
  std::uint32_t viewport_width_ = 0;
  std::uint32_t viewport_height_ = 0;
  std::size_t presented_ = 0;
  std::size_t destroyed_ = 0;
  bool last_valid_ = false;
  std::size_t last_bytes_ = 0;
};

}  // namespace

TEST(VideoSurface, FakeImplementationSatisfiesContract) {
  FakeSurface surface;
  surface.set_viewport(640, 360);

  const SurfaceInfo info = surface.info();
  EXPECT_EQ(info.width, std::uint32_t{640});
  EXPECT_EQ(info.height, std::uint32_t{360});
  const mediaflow::hal::IRenderer* const renderer = &surface.renderer();
  EXPECT_TRUE(renderer != nullptr);

  VideoToken token;
  EXPECT_TRUE(surface.present(token, FrameRef{}).ok());
  EXPECT_EQ(surface.presented(), std::size_t{1});
  EXPECT_FALSE(surface.last_valid());

  surface.on_pipeline_destroy();
  EXPECT_EQ(surface.destroyed(), std::size_t{1});
}
