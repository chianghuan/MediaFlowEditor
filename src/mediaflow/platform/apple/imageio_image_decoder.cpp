// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/imageio_image_decoder.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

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

core::BufferHandle ImageIOImageDecoder::allocate_buffer(std::size_t bytes) {
  std::lock_guard<std::mutex> lock(pool_mutex_);
  auto& pool = pools_[bytes];
  if (!pool) {
    pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(bytes), 0);
  }
  return pool->acquire();
}

core::Expected<hal::DecodedImage> ImageIOImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }

  CfGuard<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path.data()),
      static_cast<CFIndex>(path.size()), false));
  if (!url) {
    return ErrorCode::invalid_argument;
  }

  CfGuard<CGImageSourceRef> source(CGImageSourceCreateWithURL(url.ref, nullptr));
  if (!source || CGImageSourceGetCount(source.ref) == 0) {
    return ErrorCode::container_open_failed;
  }

  CfGuard<CGImageRef> cg_image;
  const std::uint32_t max_edge = std::max(options.max_width, options.max_height);
  if (max_edge > 0) {
    // 使用 ImageIO 原生缩图通道：自动应用 EXIF 旋转且解码期直接降采样，不放大原图。
    const CFStringRef keys[3] = {
        kCGImageSourceCreateThumbnailFromImageAlways,
        kCGImageSourceCreateThumbnailWithTransform,
        kCGImageSourceThumbnailMaxPixelSize,
    };
    const int max_edge_int = static_cast<int>(max_edge);
    CfGuard<CFNumberRef> max_num(
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &max_edge_int));
    const void* values[3] = {kCFBooleanTrue, kCFBooleanTrue, max_num.ref};
    CfGuard<CFDictionaryRef> thumb_opts(CFDictionaryCreate(
        kCFAllocatorDefault, reinterpret_cast<const void**>(keys), values, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    cg_image.ref = CGImageSourceCreateThumbnailAtIndex(source.ref, 0, thumb_opts.ref);
  } else {
    // 仍走 CreateThumbnailWithTransform=true 但不设上限，确保自动应用 EXIF 旋转。
    const CFStringRef keys[2] = {
        kCGImageSourceCreateThumbnailFromImageAlways,
        kCGImageSourceCreateThumbnailWithTransform,
    };
    const void* values[2] = {kCFBooleanTrue, kCFBooleanTrue};
    CfGuard<CFDictionaryRef> thumb_opts(CFDictionaryCreate(
        kCFAllocatorDefault, reinterpret_cast<const void**>(keys), values, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    cg_image.ref = CGImageSourceCreateThumbnailAtIndex(source.ref, 0, thumb_opts.ref);
  }
  if (!cg_image) {
    cg_image.ref = CGImageSourceCreateImageAtIndex(source.ref, 0, nullptr);
  }
  if (!cg_image) {
    return ErrorCode::unsupported_format;
  }

  auto width = static_cast<std::uint32_t>(CGImageGetWidth(cg_image.ref));
  auto height = static_cast<std::uint32_t>(CGImageGetHeight(cg_image.ref));
  if (width == 0 || height == 0) {
    return ErrorCode::decode_failed;
  }

  // 若两轴上限不同，按严格等比缩放到满足双轴约束。
  double scale = 1.0;
  if (options.max_width > 0 && width > options.max_width) {
    scale = std::min(scale, static_cast<double>(options.max_width) / static_cast<double>(width));
  }
  if (options.max_height > 0 && height > options.max_height) {
    scale = std::min(scale, static_cast<double>(options.max_height) / static_cast<double>(height));
  }
  if (scale < 1.0) {
    width = std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(width * scale)));
    height = std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(height * scale)));
  }

  const std::uint32_t stride = width * 4U;
  const std::size_t total_bytes =
      static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
  core::BufferHandle handle = allocate_buffer(total_bytes);
  if (!handle.valid()) {
    return ErrorCode::decode_failed;
  }
  std::memset(handle.data(), 0, total_bytes);

  CfGuard<CGColorSpaceRef> color_space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
  if (!color_space) {
    color_space.ref = CGColorSpaceCreateDeviceRGB();
  }
  if (!color_space) {
    return ErrorCode::decode_failed;
  }

  // CoreGraphics 不支持直通 Alpha 写入 BitmapContext，先以预乘 BGRA8 绘制再反预乘为直通 BGRA8。
  const CGBitmapInfo bitmap_info =
      static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
      static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
  CfGuard<CGContextRef> ctx(CGBitmapContextCreate(handle.data(), width, height, 8, stride,
                                                  color_space.ref, bitmap_info));
  if (!ctx) {
    return ErrorCode::decode_failed;
  }
  CGContextSetInterpolationQuality(ctx.ref, kCGInterpolationHigh);
  CGContextDrawImage(ctx.ref, CGRectMake(0.0, 0.0, static_cast<double>(width),
                                         static_cast<double>(height)),
                     cg_image.ref);

  // 反预乘（Premultiplied BGRA -> Straight BGRA），与 DesktopCpuRenderer 混合契约一致。
  auto* pixels = static_cast<std::uint8_t*>(handle.data());
  const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  for (std::size_t i = 0; i < count; ++i) {
    std::uint8_t* px = pixels + i * 4U;
    const std::uint8_t a = px[3];
    if (a > 0U && a < 255U) {
      px[0] = static_cast<std::uint8_t>(std::min<unsigned>(255U, (px[0] * 255U + a / 2U) / a));
      px[1] = static_cast<std::uint8_t>(std::min<unsigned>(255U, (px[1] * 255U + a / 2U) / a));
      px[2] = static_cast<std::uint8_t>(std::min<unsigned>(255U, (px[2] * 255U + a / 2U) / a));
    }
  }

  hal::DecodedImage out;
  out.frame = core::FrameRef(std::move(handle));
  out.width = width;
  out.height = height;
  out.stride = stride;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8};
  return out;
}

}  // namespace mediaflow::platform::apple
