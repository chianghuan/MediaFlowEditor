// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/wic_image_decoder.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace mediaflow::platform::windows {

namespace {

using core::ErrorCode;

template <typename T>
struct ComPtr {
  T* ptr = nullptr;
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  void reset() noexcept {
    if (ptr != nullptr) {
      ptr->Release();
      ptr = nullptr;
    }
  }
  T** put() noexcept {
    reset();
    return &ptr;
  }
  T* operator->() const noexcept { return ptr; }
  explicit operator bool() const noexcept { return ptr != nullptr; }
};

struct ComScope {
  bool should_uninit = false;
  HRESULT hr = E_FAIL;

  ComScope() {
    hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) {
      should_uninit = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
      // 调用线程已以 STA 初始化 COM（如 Win32 UI 线程），直接复用且不调用 CoUninitialize。
      hr = S_OK;
    }
  }
  ~ComScope() {
    if (should_uninit) {
      CoUninitialize();
    }
  }
  bool ok() const noexcept { return SUCCEEDED(hr); }
};

std::wstring utf8_to_wide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int needed =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
  return out;
}

WICBitmapTransformOptions resolve_exif_transform(IWICBitmapFrameDecode* frame) {
  ComPtr<IWICMetadataQueryReader> reader;
  if (FAILED(frame->GetMetadataQueryReader(reader.put())) || !reader) {
    return WICBitmapTransformRotate0;
  }
  PROPVARIANT prop;
  PropVariantInit(&prop);
  HRESULT hr = reader->GetMetadataByName(L"/app1/ifd/{ushort=274}", &prop);
  if (FAILED(hr)) {
    hr = reader->GetMetadataByName(L"/ifd/{ushort=274}", &prop);
  }
  std::uint16_t orientation = 1;
  if (SUCCEEDED(hr) && prop.vt == VT_UI2) {
    orientation = prop.uiVal;
  }
  PropVariantClear(&prop);

  switch (orientation) {
    case 2:
      return WICBitmapTransformFlipHorizontal;
    case 3:
      return WICBitmapTransformRotate180;
    case 4:
      return WICBitmapTransformFlipVertical;
    case 5:
      return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 |
                                                    WICBitmapTransformFlipHorizontal);
    case 6:
      return WICBitmapTransformRotate90;
    case 7:
      return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 |
                                                    WICBitmapTransformFlipHorizontal);
    case 8:
      return WICBitmapTransformRotate270;
    default:
      return WICBitmapTransformRotate0;
  }
}

}  // namespace

core::BufferHandle WicImageDecoder::allocate_buffer(std::size_t bytes) {
  std::lock_guard<std::mutex> lock(pool_mutex_);
  auto& pool = pools_[bytes];
  if (!pool) {
    pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(bytes), 0);
  }
  return pool->acquire();
}

core::Expected<hal::DecodedImage> WicImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }
  const std::wstring wide_path = utf8_to_wide(path);
  if (wide_path.empty()) {
    return ErrorCode::invalid_argument;
  }

  ComScope com;
  if (!com.ok()) {
    return ErrorCode::decode_failed;
  }

  ComPtr<IWICImagingFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory.put()))) ||
      !factory) {
    return ErrorCode::decode_failed;
  }

  ComPtr<IWICBitmapDecoder> decoder;
  const HRESULT open_hr = factory->CreateDecoderFromFilename(
      wide_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put());
  if (FAILED(open_hr) || !decoder) {
    if (open_hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
        open_hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
      return ErrorCode::container_open_failed;
    }
    return ErrorCode::unsupported_format;
  }

  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(decoder->GetFrame(0, frame.put())) || !frame) {
    return ErrorCode::decode_failed;
  }

  IWICBitmapSource* current_source = frame.ptr;

  // 1. 应用 EXIF 方向（若存在旋转/翻转）。
  ComPtr<IWICBitmapFlipRotator> rotator;
  const WICBitmapTransformOptions orient = resolve_exif_transform(frame.ptr);
  if (orient != WICBitmapTransformRotate0) {
    if (SUCCEEDED(factory->CreateBitmapFlipRotator(rotator.put())) && rotator &&
        SUCCEEDED(rotator->Initialize(current_source, orient))) {
      current_source = rotator.ptr;
    }
  }

  UINT width = 0;
  UINT height = 0;
  if (FAILED(current_source->GetSize(&width, &height)) || width == 0 || height == 0) {
    return ErrorCode::decode_failed;
  }

  // 2. 若超过尺寸上限，在 WIC 管线内等比降采样。
  double scale = 1.0;
  if (options.max_width > 0 && width > options.max_width) {
    scale = std::min(scale, static_cast<double>(options.max_width) / static_cast<double>(width));
  }
  if (options.max_height > 0 && height > options.max_height) {
    scale = std::min(scale, static_cast<double>(options.max_height) / static_cast<double>(height));
  }
  ComPtr<IWICBitmapScaler> scaler;
  if (scale < 1.0) {
    const UINT dst_w =
        std::max<UINT>(1U, static_cast<UINT>(std::lround(static_cast<double>(width) * scale)));
    const UINT dst_h =
        std::max<UINT>(1U, static_cast<UINT>(std::lround(static_cast<double>(height) * scale)));
    if (SUCCEEDED(factory->CreateBitmapScaler(scaler.put())) && scaler &&
        SUCCEEDED(scaler->Initialize(current_source, dst_w, dst_h, WICBitmapInterpolationModeFant))) {
      current_source = scaler.ptr;
      width = dst_w;
      height = dst_h;
    }
  }

  // 3. 若图片内嵌非 sRGB ICC Profile（如 Display P3 / AdobeRGB），经 WIC 色彩变换转入标准 sRGB，
  //    再输出统一 32-bit BGRA 工作空间，避免广色域图片在 Windows 上偏灰/偏色。
  ComPtr<IWICColorTransform> color_transform;
  IWICBitmapSource* pixel_source = nullptr;

  UINT ctx_count = 0;
  if (SUCCEEDED(frame->GetColorContexts(0, nullptr, &ctx_count)) && ctx_count > 0) {
    ComPtr<IWICColorContext> src_ctx;
    if (SUCCEEDED(factory->CreateColorContext(src_ctx.put())) && src_ctx) {
      IWICColorContext* raw_ctx = src_ctx.ptr;
      UINT actual = 0;
      if (SUCCEEDED(frame->GetColorContexts(1, &raw_ctx, &actual)) && actual == 1) {
        WICColorContextType ctx_type = WICColorContextUninitialized;
        UINT exif_space = 0;
        const bool is_icc_profile =
            SUCCEEDED(src_ctx->GetType(&ctx_type)) && ctx_type == WICColorContextProfile;
        const bool is_non_srgb_exif =
            ctx_type == WICColorContextExifColorSpace &&
            SUCCEEDED(src_ctx->GetExifColorSpace(&exif_space)) && exif_space != 1U;
        if (is_icc_profile || is_non_srgb_exif) {
          ComPtr<IWICColorContext> dst_srgb;
          if (SUCCEEDED(factory->CreateColorContext(dst_srgb.put())) && dst_srgb &&
              SUCCEEDED(dst_srgb->InitializeFromExifColorSpace(1U)) &&
              SUCCEEDED(factory->CreateColorTransformer(color_transform.put())) && color_transform &&
              SUCCEEDED(color_transform->Initialize(current_source, src_ctx.ptr, dst_srgb.ptr,
                                                    GUID_WICPixelFormat32bppBGRA))) {
            pixel_source = color_transform.ptr;
          }
        }
      }
    }
  }

  // 4. 兜底或无 ICC 路径：直接转换为 32-bit BGRA（直通 Alpha，与 DesktopCpuRenderer 一致）。
  ComPtr<IWICFormatConverter> converter;
  if (pixel_source == nullptr) {
    if (FAILED(factory->CreateFormatConverter(converter.put())) || !converter) {
      return ErrorCode::decode_failed;
    }
    if (FAILED(converter->Initialize(current_source, GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
      return ErrorCode::unsupported_format;
    }
    pixel_source = converter.ptr;
  }

  const std::uint32_t stride = static_cast<std::uint32_t>(width) * 4U;
  const std::size_t total_bytes =
      static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
  core::BufferHandle handle = allocate_buffer(total_bytes);
  if (!handle.valid()) {
    return ErrorCode::decode_failed;
  }

  if (FAILED(pixel_source->CopyPixels(nullptr, stride, static_cast<UINT>(total_bytes),
                                      static_cast<BYTE*>(handle.data())))) {
    return ErrorCode::decode_failed;
  }

  hal::DecodedImage out;
  out.frame = core::FrameRef(std::move(handle));
  out.width = static_cast<std::uint32_t>(width);
  out.height = static_cast<std::uint32_t>(height);
  out.stride = stride;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8};
  return out;
}

}  // namespace mediaflow::platform::windows
