// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/win32_display_color.hpp"
#include "mediaflow/platform/windows/win32_surface.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::platform::windows::DisplayColorMatrix3x3;
using mediaflow::platform::windows::compute_display_color_from_icc;
using mediaflow::platform::windows::compute_display_color_from_primaries;

void write_be_u32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_s15fixed16(std::uint8_t* p, double val) noexcept {
  const auto fixed = static_cast<std::int32_t>(std::llround(val * 65536.0));
  write_be_u32(p, static_cast<std::uint32_t>(fixed));
}

// 构造合法的最小 RGB 矩阵型 ICC Profile（含 rXYZ / gXYZ / bXYZ 标签）。
std::vector<std::uint8_t> make_matrix_icc(double rx, double ry, double rz, double gx, double gy,
                                          double gz, double bx, double by, double bz) {
  const std::size_t tag_table_end = 132U + 3U * 12U;
  std::vector<std::uint8_t> buf(tag_table_end + 3U * 20U, 0);
  write_be_u32(buf.data(), static_cast<std::uint32_t>(buf.size()));
  std::memcpy(buf.data() + 16, "RGB ", 4);
  std::memcpy(buf.data() + 36, "acsp", 4);
  write_be_u32(buf.data() + 128, 3U);

  const char* tags[3] = {"rXYZ", "gXYZ", "bXYZ"};
  const double vals[3][3] = {{rx, ry, rz}, {gx, gy, gz}, {bx, by, bz}};
  for (std::size_t i = 0; i < 3; ++i) {
    const std::uint32_t offset = static_cast<std::uint32_t>(tag_table_end + i * 20U);
    std::uint8_t* entry = buf.data() + 132U + i * 12U;
    std::memcpy(entry, tags[i], 4);
    write_be_u32(entry + 4, offset);
    write_be_u32(entry + 8, 20U);

    std::uint8_t* data = buf.data() + offset;
    std::memcpy(data, "XYZ ", 4);
    write_s15fixed16(data + 8, vals[i][0]);
    write_s15fixed16(data + 12, vals[i][1]);
    write_s15fixed16(data + 16, vals[i][2]);
  }
  return buf;
}

}  // namespace

TEST(Win32DisplayColor, StandardSrgbPrimariesDisableExtraMatrix) {
  const DisplayColorMatrix3x3 m = compute_display_color_from_primaries(
      0.640, 0.330, 0.300, 0.600, 0.150, 0.060, 0.3127, 0.3290);
  EXPECT_FALSE(m.enabled);
}

TEST(Win32DisplayColor, DisplayP3PrimariesCompressSrgbRedAndPreserveGray) {
  const DisplayColorMatrix3x3 m = compute_display_color_from_primaries(
      0.680, 0.320, 0.265, 0.690, 0.150, 0.060, 0.3127, 0.3290);
  ASSERT_TRUE(m.enabled);

  // sRGB 纯红 (1, 0, 0) 映射到 Display P3 线性 RGB ≈ (0.8225, 0.0332, 0.0171)
  EXPECT_TRUE(std::abs(m.row0[0] - 0.8225F) < 0.01F);
  EXPECT_TRUE(std::abs(m.row1[0] - 0.0332F) < 0.01F);
  EXPECT_TRUE(std::abs(m.row2[0] - 0.0171F) < 0.01F);

  // 中性灰 (1, 1, 1) 保持不变（行和 == 1.0）
  EXPECT_TRUE(std::abs((m.row0[0] + m.row0[1] + m.row0[2]) - 1.0F) < 0.005F);
  EXPECT_TRUE(std::abs((m.row1[0] + m.row1[1] + m.row1[2]) - 1.0F) < 0.005F);
  EXPECT_TRUE(std::abs((m.row2[0] + m.row2[1] + m.row2[2]) - 1.0F) < 0.005F);
}

TEST(Win32DisplayColor, ParsesIccMatrixProfileAndRejectsInvalidData) {
  // 1) 标准 IEC sRGB ICC（D50-adapted）→ 应识别为标准 sRGB 并关闭额外矩阵
  const auto srgb_icc = make_matrix_icc(0.4360657, 0.2224884, 0.0139160, 0.3851471, 0.7168732,
                                        0.0970764, 0.1430664, 0.0606079, 0.7140961);
  EXPECT_FALSE(compute_display_color_from_icc(srgb_icc.data(), srgb_icc.size()).enabled);

  // 2) Display P3 ICC（D50-adapted）→ 启用广色域压缩矩阵
  const auto p3_icc = make_matrix_icc(0.5151215, 0.2411957, -0.0010529, 0.2919769, 0.6922455,
                                      0.0418854, 0.1571045, 0.0665741, 0.7840729);
  const DisplayColorMatrix3x3 m = compute_display_color_from_icc(p3_icc.data(), p3_icc.size());
  ASSERT_TRUE(m.enabled);
  EXPECT_TRUE(std::abs(m.row0[0] - 0.8225F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row0[0] + m.row0[1] + m.row0[2]) - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row1[0] + m.row1[1] + m.row1[2]) - 1.0F) < 0.01F);
  EXPECT_TRUE(std::abs((m.row2[0] + m.row2[1] + m.row2[2]) - 1.0F) < 0.01F);

  // 3) 截断 / 无效数据安全返回未启用
  const std::uint8_t garbage[16] = {0};
  EXPECT_FALSE(compute_display_color_from_icc(garbage, sizeof(garbage)).enabled);
  EXPECT_FALSE(compute_display_color_from_icc(nullptr, 0).enabled);
}

#if defined(MEDIAFLOW_HAS_VULKAN)
TEST(Win32VulkanSurface, PresentsNativeTextureViaSwapchainAndCleansUpSafely) {
  using namespace mediaflow::hal;
  using mediaflow::platform::windows::DesktopSurfaceConfig;
  using mediaflow::platform::windows::DesktopVideoSurface;

  DesktopSurfaceConfig cfg;
  cfg.width = 160;
  cfg.height = 90;
  cfg.title = L"MediaFlow Vulkan Surface Test";
  cfg.prefer_vulkan = true;

  DesktopVideoSurface surface(cfg);
  ASSERT_TRUE(surface.create().ok());
  if (!surface.using_vulkan()) {
    surface.close();
    surface.run_message_loop();
    return;
  }

  RendererConfig rcfg;
  rcfg.output = TextureDescriptor{TextureKind::native_texture, PixelFormat::bgra8, 160, 90};
  rcfg.output_color = ColorInfo{ColorPrimaries::bt709, TransferFunction::sdr,
                                MatrixCoefficients::identity, ColorRange::full, BitDepth::bit8};
  ASSERT_TRUE(surface.renderer().compositor_renderer()->configure(rcfg).ok());

  RenderRequest rreq;
  auto rendered = mediaflow::core::sync_wait(
      surface.renderer().compositor_renderer()->render(rreq, mediaflow::core::VideoToken{}));
  ASSERT_TRUE(rendered.has_value());

  ASSERT_TRUE(surface.present(mediaflow::core::VideoToken{}, rendered.value().frame).ok());
  EXPECT_EQ(surface.presented(), std::uint64_t{1});

  surface.on_pipeline_destroy();
  surface.close();
  EXPECT_EQ(surface.run_message_loop(), 0);
}
#endif
