// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cstddef>
#include <cstdint>

#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/editor/present_geometry.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::editor::fit_into;
using mediaflow::editor::PresentRect;

}  // namespace

TEST(PresentGeometry, SameSizeFillsViewport) {
  const PresentRect rect = fit_into(1280, 720, 1280, 720);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{1280});
  EXPECT_EQ(rect.height, std::uint32_t{720});
}

TEST(PresentGeometry, ScaledDownKeepsAspectAndCenters) {
  // 画布与视口同为 16:9：等比缩小到视口，无留边。
  const PresentRect rect = fit_into(1280, 720, 640, 360);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{640});
  EXPECT_EQ(rect.height, std::uint32_t{360});
}

TEST(PresentGeometry, MismatchedAspectLetterboxes) {
  // 16:9 画布放进正方形视口：宽度铺满，上下留黑边，不拉伸。
  const PresentRect rect = fit_into(1280, 720, 1000, 1000);
  EXPECT_EQ(rect.x, std::uint32_t{0});
  EXPECT_EQ(rect.width, std::uint32_t{1000});
  EXPECT_EQ(rect.height, std::uint32_t{563});
  EXPECT_EQ(rect.y, std::uint32_t{218});
  EXPECT_TRUE(rect.y + rect.height <= 1000);
}

TEST(PresentGeometry, TallCanvasPillarboxesHorizontally) {
  // 9:16 竖屏画布放进横屏视口：高度铺满，左右留边。
  const PresentRect rect = fit_into(720, 1280, 1000, 500);
  EXPECT_EQ(rect.y, std::uint32_t{0});
  EXPECT_EQ(rect.height, std::uint32_t{500});
  EXPECT_EQ(rect.width, std::uint32_t{281});
  EXPECT_EQ(rect.x, std::uint32_t{359});
}

TEST(PresentGeometry, ZeroDimensionYieldsEmptyRect) {
  const PresentRect zero_canvas = fit_into(0, 720, 640, 360);
  EXPECT_EQ(zero_canvas.width, std::uint32_t{0});
  EXPECT_EQ(zero_canvas.height, std::uint32_t{0});

  const PresentRect zero_viewport = fit_into(1280, 720, 0, 360);
  EXPECT_EQ(zero_viewport.width, std::uint32_t{0});
  EXPECT_EQ(zero_viewport.height, std::uint32_t{0});
}

TEST(PresentGeometry, AspectFillCenterCropsHorizontallyForTallTarget) {
  // 16:9 横屏画布铺满 9:16 竖屏目标：目标全铺满，源画布保留完整高度并居中裁切左右。
  const mediaflow::editor::PresentMapping mapping = mediaflow::editor::compute_present_mapping(
      1280, 720, 720, 1280, mediaflow::editor::FillMode::aspect_fill);
  EXPECT_EQ(mapping.dst.x, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.y, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.width, std::uint32_t{720});
  EXPECT_EQ(mapping.dst.height, std::uint32_t{1280});
  EXPECT_EQ(mapping.src.y, std::uint32_t{0});
  EXPECT_EQ(mapping.src.height, std::uint32_t{720});
  EXPECT_EQ(mapping.src.width, std::uint32_t{405});
  EXPECT_EQ(mapping.src.x, std::uint32_t{437});
}

TEST(PresentGeometry, StretchMapsFullCanvasToFullTarget) {
  const mediaflow::editor::PresentMapping mapping = mediaflow::editor::compute_present_mapping(
      1280, 720, 800, 800, mediaflow::editor::FillMode::stretch);
  EXPECT_EQ(mapping.src.x, std::uint32_t{0});
  EXPECT_EQ(mapping.src.y, std::uint32_t{0});
  EXPECT_EQ(mapping.src.width, std::uint32_t{1280});
  EXPECT_EQ(mapping.src.height, std::uint32_t{720});
  EXPECT_EQ(mapping.dst.x, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.y, std::uint32_t{0});
  EXPECT_EQ(mapping.dst.width, std::uint32_t{800});
  EXPECT_EQ(mapping.dst.height, std::uint32_t{800});
}
