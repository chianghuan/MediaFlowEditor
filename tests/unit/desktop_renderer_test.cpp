// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/renderer.hpp"
#include "mediaflow/platform/common/cpu_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BufferHandle;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FrameRef;
using mediaflow::core::VideoToken;
using mediaflow::hal::BlendMode;
using mediaflow::hal::ExternalTexture;
using mediaflow::hal::GpuTexture;
using mediaflow::hal::IGpuContext;
using mediaflow::hal::ImportedTexture;
using mediaflow::hal::PixelFormat;
using mediaflow::hal::RenderLayer;
using mediaflow::hal::RenderRequest;
using mediaflow::hal::RenderResult;
using mediaflow::hal::RendererConfig;
using mediaflow::hal::TextureDescriptor;
using mediaflow::hal::TextureKind;
using mediaflow::platform::common::DesktopCpuRenderer;
using mediaflow::platform::common::DesktopGpuContext;

FrameRef make_solid_frame(IGpuContext& context, std::uint32_t width,
                          std::uint32_t height, PixelFormat format,
                          const std::array<std::uint8_t, 4>& bgra) {
  BufferHandle handle =
      context.texture_pool(TextureDescriptor{TextureKind::cpu_buffer, format, width, height})
          .acquire();
  if (!handle.valid()) {
    return {};
  }
  auto* texture = handle.as<GpuTexture>();
  auto* pixels = static_cast<std::uint8_t*>(const_cast<void*>(texture->native_texture));
  for (std::size_t index = 0; index < static_cast<std::size_t>(width) * height; ++index) {
    if (format == PixelFormat::rgba8) {
      pixels[index * 4] = bgra[2];
      pixels[index * 4 + 1] = bgra[1];
      pixels[index * 4 + 2] = bgra[0];
    } else {
      pixels[index * 4] = bgra[0];
      pixels[index * 4 + 1] = bgra[1];
      pixels[index * 4 + 2] = bgra[2];
    }
    pixels[index * 4 + 3] = bgra[3];
  }
  return FrameRef(std::move(handle));
}

RendererConfig make_renderer_config(std::uint32_t width, std::uint32_t height,
                                    PixelFormat format = PixelFormat::bgra8) {
  RendererConfig config;
  config.output = TextureDescriptor{TextureKind::cpu_buffer, format, width, height};
  return config;
}

Expected<RenderResult> render_layers(DesktopCpuRenderer& renderer,
                                     const std::vector<RenderLayer>& layers) {
  RenderRequest request;
  request.layers = layers;
  request.pts = std::chrono::milliseconds(33);
  VideoToken token;
  token.context.epoch = 1;
  return mediaflow::core::sync_wait(renderer.compositor_renderer()->render(request, token));
}

const std::uint8_t* output_pixel(const RenderResult& result, std::size_t x, std::size_t y) {
  const auto* texture = result.frame.as<GpuTexture>();
  const auto* pixels = static_cast<const std::uint8_t*>(texture->native_texture);
  return pixels + (y * texture->width + x) * 4;
}

void expect_bgra(const std::uint8_t* pixel, std::uint8_t blue, std::uint8_t green,
                 std::uint8_t red, int tolerance = 1) {
  EXPECT_NEAR(pixel[0], blue, tolerance);
  EXPECT_NEAR(pixel[1], green, tolerance);
  EXPECT_NEAR(pixel[2], red, tolerance);
  EXPECT_EQ(pixel[3], std::uint8_t{255});
}

}  // namespace

TEST(DesktopGpuContext, TexturePoolsAreIsolatedByDescriptor) {
  DesktopGpuContext context;
  const TextureDescriptor small_bgra{TextureKind::cpu_buffer, PixelFormat::bgra8, 2, 2};
  const TextureDescriptor large_bgra{TextureKind::cpu_buffer, PixelFormat::bgra8, 4, 2};
  const TextureDescriptor small_rgba{TextureKind::cpu_buffer, PixelFormat::rgba8, 2, 2};
  const TextureDescriptor small_native{TextureKind::native_texture, PixelFormat::bgra8, 2, 2};

  auto& small = context.texture_pool(small_bgra);
  auto& large = context.texture_pool(large_bgra);
  auto& rgba = context.texture_pool(small_rgba);
  auto& native = context.texture_pool(small_native);

  EXPECT_TRUE(&small == &context.texture_pool(small_bgra));
  EXPECT_TRUE(&small != &large);
  EXPECT_TRUE(&small != &rgba);
  EXPECT_TRUE(&small != &native);

  BufferHandle small_handle = small.acquire();
  BufferHandle large_handle = large.acquire();
  ASSERT_TRUE(small_handle.valid());
  ASSERT_TRUE(large_handle.valid());
  EXPECT_TRUE(small_handle.data() != large_handle.data());
  EXPECT_EQ(small.live_count(), std::size_t{1});
  EXPECT_EQ(large.live_count(), std::size_t{1});

  const auto* small_texture = small_handle.as<GpuTexture>();
  const auto* large_texture = large_handle.as<GpuTexture>();
  ASSERT_TRUE(small_texture != nullptr);
  ASSERT_TRUE(large_texture != nullptr);
  EXPECT_EQ(small_texture->width, std::uint32_t{2});
  EXPECT_EQ(large_texture->width, std::uint32_t{4});
}

TEST(DesktopGpuContext, AllocatedTextureHasZeroPayloadSizeAndCompletedFence) {
  DesktopGpuContext context;
  auto& pool = context.texture_pool(
      TextureDescriptor{TextureKind::cpu_buffer, PixelFormat::bgra8, 2, 1});
  BufferHandle handle = pool.acquire();
  ASSERT_TRUE(handle.valid());
  EXPECT_EQ(handle.size(), std::size_t{0});

  const auto* texture = handle.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  ASSERT_TRUE(texture->native_texture != nullptr);
  EXPECT_EQ(texture->completion_fence, std::uint64_t{0});
  EXPECT_TRUE(texture->kind == TextureKind::cpu_buffer);
  EXPECT_TRUE(texture->format == PixelFormat::bgra8);
}

TEST(DesktopGpuContext, CpuImportUsesSourcePointerWithoutCopy) {
  DesktopGpuContext context;
  std::array<std::uint8_t, 16> pixels{1, 2, 3, 255};
  ExternalTexture external;
  external.native_handle = pixels.data();
  external.kind = TextureKind::cpu_buffer;
  external.format = PixelFormat::bgra8;
  external.width = 2;
  external.height = 2;

  Expected<ImportedTexture> imported = context.import_texture(external);
  ASSERT_TRUE(imported.has_value());
  ASSERT_TRUE(imported.value().frame.valid());
  EXPECT_EQ(imported.value().frame.size(), std::size_t{0});
  EXPECT_EQ(imported.value().completion_fence, std::uint64_t{0});

  const auto* texture = imported.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->native_texture == pixels.data());
  EXPECT_EQ(texture->completion_fence, std::uint64_t{0});
  EXPECT_EQ(texture->width, std::uint32_t{2});
  EXPECT_EQ(texture->height, std::uint32_t{2});
}

TEST(DesktopGpuContext, CpuImportKeepsSourceFrameAlive) {
  mediaflow::core::FrameBufferPool source_pool(mediaflow::core::byte_buffer_traits(16), 0);
  ExternalTexture external;
  external.kind = TextureKind::cpu_buffer;
  external.format = PixelFormat::bgra8;
  external.width = 2;
  external.height = 2;

  {
    DesktopGpuContext context;
    Expected<ImportedTexture> imported = ErrorCode::not_ready;
    {
      FrameRef source{source_pool.acquire()};
      ASSERT_TRUE(source.valid());
      external.native_handle = source.payload();
      external.owner = source;
      imported = context.import_texture(external);
      ASSERT_TRUE(imported.has_value());
    }
    external.owner.reset();

    EXPECT_EQ(source_pool.live_count(), std::size_t{1});
    const auto* texture = imported.value().frame.as<GpuTexture>();
    ASSERT_TRUE(texture != nullptr);
    EXPECT_TRUE(texture->native_texture == external.native_handle);

    // 释放导入句柄后，池内保留槽位必须立即释放上游 owner，不再反向钉住 source_pool。
    imported.value().frame.reset();
    EXPECT_EQ(source_pool.live_count(), std::size_t{0});
  }
  EXPECT_EQ(source_pool.live_count(), std::size_t{0});
}

TEST(DesktopGpuContext, NativeTextureImportIsUnsupported) {
  DesktopGpuContext context;
  std::array<std::uint8_t, 4> pixels{};
  ExternalTexture external;
  external.native_handle = pixels.data();
  external.kind = TextureKind::native_texture;
  external.format = PixelFormat::bgra8;
  external.width = 1;
  external.height = 1;

  EXPECT_EQ(context.import_texture(external).error(), ErrorCode::unsupported_format);
}

TEST(DesktopCpuRenderer, SourceOverRespectsLayerOrderAndOpacity) {
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(1, 1)).ok());

  std::vector<RenderLayer> layers(2);
  layers[0].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {255, 0, 0, 255});
  layers[1].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {0, 0, 255, 255});
  layers[1].opacity = 0.5F;
  layers[1].blend = BlendMode::source_over;

  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  expect_bgra(output_pixel(result.value(), 0, 0), 128, 0, 128);
}

TEST(DesktopCpuRenderer, AddBlendAddsOpacityScaledColorAndSaturates) {
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(1, 1)).ok());

  std::vector<RenderLayer> layers(2);
  layers[0].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {100, 20, 0, 255});
  layers[1].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {100, 0, 200, 255});
  layers[1].opacity = 0.5F;
  layers[1].blend = BlendMode::add;

  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  expect_bgra(output_pixel(result.value(), 0, 0), 150, 20, 100);
}

TEST(DesktopCpuRenderer, MultiplyBlendAppliesSourceColorAndOpacity) {
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(1, 1)).ok());

  std::vector<RenderLayer> layers(2);
  layers[0].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {100, 80, 60, 255});
  layers[1].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {128, 255, 0, 255});
  layers[1].opacity = 0.5F;
  layers[1].blend = BlendMode::multiply;

  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  expect_bgra(output_pixel(result.value(), 0, 0), 75, 80, 30);
}

TEST(DesktopCpuRenderer, MatrixScaleAndTranslationUseNearestNeighbor) {
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(4, 4)).ok());

  std::vector<RenderLayer> layers(1);
  layers[0].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::bgra8,
                                       {0, 255, 0, 255});
  layers[0].transform[0] = 2.0F;
  layers[0].transform[5] = 2.0F;
  layers[0].transform[12] = 1.0F;
  layers[0].transform[13] = 1.0F;

  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  expect_bgra(output_pixel(result.value(), 0, 0), 0, 0, 0);
  expect_bgra(output_pixel(result.value(), 1, 1), 0, 255, 0);
  expect_bgra(output_pixel(result.value(), 2, 2), 0, 255, 0);
  expect_bgra(output_pixel(result.value(), 3, 3), 0, 0, 0);
}

TEST(DesktopCpuRenderer, RgbaInputAndOutputConfigurationProduceBgra) {
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(1, 1, PixelFormat::rgba8)).ok());

  std::vector<RenderLayer> layers(1);
  layers[0].texture = make_solid_frame(renderer.context(), 1, 1, PixelFormat::rgba8,
                                       {10, 20, 30, 255});
  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  const auto* texture = result.value().frame.as<GpuTexture>();
  ASSERT_TRUE(texture != nullptr);
  EXPECT_TRUE(texture->format == PixelFormat::bgra8);
  expect_bgra(output_pixel(result.value(), 0, 0), 10, 20, 30);
}

TEST(DesktopCpuRenderer, UnsupportedOutputFormatIsRejected) {
  DesktopCpuRenderer renderer;
  EXPECT_EQ(renderer.compositor_renderer()->configure(make_renderer_config(16, 16, PixelFormat::nv12)).error(),
            ErrorCode::unsupported_format);

  RendererConfig native_output = make_renderer_config(16, 16);
  native_output.output.kind = TextureKind::native_texture;
  EXPECT_EQ(renderer.compositor_renderer()->configure(native_output).error(), ErrorCode::unsupported_format);
}

TEST(DesktopCpuRenderer, FullCoverSimdBgraAndPipBoundingBoxCompositeAccurately) {
  // 40x8：覆盖 1:1 满画布跳过清黑 + NEON(16px)/AVX2(8px) SIMD 直拷路径，以及画中画包围盒裁剪。
  DesktopCpuRenderer renderer;
  ASSERT_TRUE(renderer.compositor_renderer()->configure(make_renderer_config(40, 8, PixelFormat::bgra8)).ok());

  std::vector<RenderLayer> layers(2);
  layers[0].texture =
      make_solid_frame(renderer.context(), 40, 8, PixelFormat::bgra8, {10, 20, 30, 255});
  layers[1].texture =
      make_solid_frame(renderer.context(), 20, 4, PixelFormat::rgba8, {200, 100, 50, 255});
  layers[1].transform[0] = 0.5F;
  layers[1].transform[5] = 0.5F;
  layers[1].transform[12] = 20.0F;
  layers[1].transform[13] = 4.0F;

  Expected<RenderResult> result = render_layers(renderer, layers);
  ASSERT_TRUE(result.has_value());
  // 背景区（未被画中画覆盖）
  expect_bgra(output_pixel(result.value(), 0, 0), 10, 20, 30);
  expect_bgra(output_pixel(result.value(), 39, 3), 10, 20, 30);
  // 画中画区（[20, 30) x [4, 6)）
  expect_bgra(output_pixel(result.value(), 20, 4), 200, 100, 50);
  expect_bgra(output_pixel(result.value(), 29, 5), 200, 100, 50);
  // 画中画右侧越界恢复背景
  expect_bgra(output_pixel(result.value(), 30, 4), 10, 20, 30);
}
