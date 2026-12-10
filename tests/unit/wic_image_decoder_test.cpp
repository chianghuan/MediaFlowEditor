// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/wic_image_decoder.hpp"
#include "mediaflow/platform/windows/windows_backends.hpp"

#include <cstdint>
#include <filesystem>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::BackendKind;
using mediaflow::core::BackendRegistry;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::hal::DecodedImage;
using mediaflow::hal::ImageDecodeOptions;
using mediaflow::hal::PixelFormat;
using mediaflow::platform::windows::WicImageDecoder;
using mediaflow::platform::windows::kWicImageDecoderName;
using mediaflow::platform::windows::register_windows_backends;

std::filesystem::path sample_png_path() {
  return std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests" / "data" / "media-720p" /
         "badge-overlay.png";
}

}  // namespace

TEST(WicImageDecoder, RegistersViaBackendRegistryAndDecodesTransparentPng) {
  BackendRegistry registry;
  ASSERT_TRUE(register_windows_backends(registry).ok());
  EXPECT_TRUE(registry.supports(BackendKind::image_decoder, kWicImageDecoderName));

  auto created = registry.create(BackendKind::image_decoder, kWicImageDecoderName);
  ASSERT_TRUE(created.has_value());
  auto* decoder = dynamic_cast<mediaflow::hal::IImageDecoder*>(created.value().get());
  ASSERT_TRUE(decoder != nullptr);

  const std::filesystem::path png_path = sample_png_path();
  ASSERT_TRUE(std::filesystem::exists(png_path));

  const Expected<DecodedImage> decoded = decoder->decode_file(png_path.string());
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 360U);
  EXPECT_EQ(decoded.value().height, 110U);
  EXPECT_EQ(decoded.value().format, PixelFormat::bgra8);
  ASSERT_TRUE(decoded.value().frame.valid());

  const auto* px = decoded.value().frame.as<std::uint8_t>();
  // 圆角外左上角 (0, 0) 必须完全透明（alpha == 0）。
  EXPECT_EQ(px[3], 0U);
  // 中心半透明毛玻璃背景 (180, 90) 应保留半透明 alpha（非 0 且非 255）。
  const std::size_t mid = (90U * 360U + 180U) * 4U;
  EXPECT_TRUE(px[mid + 3] > 0U && px[mid + 3] < 255U);
}

TEST(WicImageDecoder, DownsamplesAndHandlesMissingFile) {
  WicImageDecoder decoder;
  ImageDecodeOptions opts;
  opts.max_width = 180;
  opts.max_height = 180;
  const Expected<DecodedImage> decoded = decoder.decode_file(sample_png_path().string(), opts);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded.value().width, 180U);
  EXPECT_EQ(decoded.value().height, 55U);

  EXPECT_EQ(decoder.decode_file("").error(), ErrorCode::invalid_argument);
  EXPECT_EQ(decoder.decode_file("nonexistent_wic_file_99999.png").error(),
            ErrorCode::container_open_failed);
}
