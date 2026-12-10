// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/imageio_image_encoder.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mediaflow/core/platform/atomic_file.hpp"

namespace mediaflow::platform::apple {

namespace {

using core::ErrorCode;

template <typename T>
struct CfGuard {
  T ref = nullptr;
  explicit CfGuard(T value = nullptr) noexcept : ref(value) {}
  ~CfGuard() {
    if (ref != nullptr) {
      CFRelease(ref);
    }
  }
  CfGuard(const CfGuard&) = delete;
  CfGuard& operator=(const CfGuard&) = delete;
  explicit operator bool() const noexcept { return ref != nullptr; }
};

}  // namespace

core::Expected<std::vector<std::uint8_t>> ImageIOImageEncoder::encode_to_memory(
    const hal::ImageInput& image, const hal::ImageEncodeOptions& options) {
  if (image.data == nullptr || image.width == 0 || image.height == 0) {
    return ErrorCode::invalid_argument;
  }
  if (image.format != hal::PixelFormat::bgra8 && image.format != hal::PixelFormat::rgba8) {
    return ErrorCode::unsupported_format;
  }

  CFStringRef uti = nullptr;
  switch (options.format) {
    case hal::ImageEncodeFormat::png:
      uti = CFSTR("public.png");
      break;
    case hal::ImageEncodeFormat::jpeg:
      uti = CFSTR("public.jpeg");
      break;
    case hal::ImageEncodeFormat::bmp:
      uti = CFSTR("com.microsoft.bmp");
      break;
    case hal::ImageEncodeFormat::yuv420p:
      return ErrorCode::unsupported_format;
  }

  const std::uint32_t src_stride = image.stride > 0 ? image.stride : image.width * 4U;
  if (src_stride < image.width * 4U) {
    return ErrorCode::invalid_argument;
  }

  // 统一打包为直通 RGBA8（kCGImageAlphaLast，PNG 保留透明；JPEG 用 kCGImageAlphaNoneSkipLast）。
  const std::uint32_t dst_stride = image.width * 4U;
  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(dst_stride) * image.height);
  const bool src_is_rgba = (image.format == hal::PixelFormat::rgba8);
  for (std::uint32_t y = 0; y < image.height; ++y) {
    const std::uint8_t* src_row = image.data + static_cast<std::size_t>(y) * src_stride;
    std::uint8_t* dst_row = rgba.data() + static_cast<std::size_t>(y) * dst_stride;
    if (src_is_rgba) {
      std::memcpy(dst_row, src_row, dst_stride);
    } else {
      for (std::uint32_t x = 0; x < image.width; ++x) {
        dst_row[x * 4 + 0] = src_row[x * 4 + 2];
        dst_row[x * 4 + 1] = src_row[x * 4 + 1];
        dst_row[x * 4 + 2] = src_row[x * 4 + 0];
        dst_row[x * 4 + 3] = src_row[x * 4 + 3];
      }
    }
  }

  CfGuard<CFDataRef> pixel_data(CFDataCreate(kCFAllocatorDefault, rgba.data(),
                                             static_cast<CFIndex>(rgba.size())));
  CfGuard<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(pixel_data.ref));
  CfGuard<CGColorSpaceRef> color_space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
  if (!color_space) {
    color_space.ref = CGColorSpaceCreateDeviceRGB();
  }
  const CGBitmapInfo bitmap_info =
      static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big) |
      static_cast<CGBitmapInfo>(options.format == hal::ImageEncodeFormat::jpeg
                                    ? kCGImageAlphaNoneSkipLast
                                    : kCGImageAlphaLast);
  CfGuard<CGImageRef> cg_image(CGImageCreate(image.width, image.height, 8, 32, dst_stride,
                                             color_space.ref, bitmap_info, provider.ref, nullptr,
                                             false, kCGRenderingIntentDefault));
  if (!cg_image) {
    return ErrorCode::encode_failed;
  }

  CfGuard<CFMutableDataRef> encoded_data(CFDataCreateMutable(kCFAllocatorDefault, 0));
  CfGuard<CGImageDestinationRef> dest(
      CGImageDestinationCreateWithData(encoded_data.ref, uti, 1, nullptr));
  if (!dest) {
    return ErrorCode::unsupported_format;
  }

  CfGuard<CFDictionaryRef> dest_props;
  if (options.format == hal::ImageEncodeFormat::jpeg) {
    const double quality = static_cast<double>(std::clamp(options.jpeg_quality, 1, 100)) / 100.0;
    CfGuard<CFNumberRef> q_num(CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &quality));
    const void* keys[1] = {kCGImageDestinationLossyCompressionQuality};
    const void* values[1] = {q_num.ref};
    dest_props.ref = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
  }
  CGImageDestinationAddImage(dest.ref, cg_image.ref, dest_props.ref);
  if (!CGImageDestinationFinalize(dest.ref)) {
    return ErrorCode::encode_failed;
  }

  const auto* ptr = CFDataGetBytePtr(encoded_data.ref);
  const auto len = static_cast<std::size_t>(CFDataGetLength(encoded_data.ref));
  return std::vector<std::uint8_t>(ptr, ptr + len);
}

core::Status ImageIOImageEncoder::encode_to_file(const hal::ImageInput& image,
                                                 std::string_view path,
                                                 const hal::ImageEncodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }
  core::Expected<std::vector<std::uint8_t>> encoded = encode_to_memory(image, options);
  if (!encoded) {
    return encoded.error();
  }
  return core::atomic_write_file(path, encoded.value());
}

}  // namespace mediaflow::platform::apple
