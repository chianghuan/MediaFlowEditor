// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/wic_image_encoder.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mediaflow/core/platform/atomic_file.hpp"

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

}  // namespace

core::Expected<std::vector<std::uint8_t>> WicImageEncoder::encode_to_memory(
    const hal::ImageInput& image, const hal::ImageEncodeOptions& options) {
  if (image.data == nullptr || image.width == 0 || image.height == 0) {
    return ErrorCode::invalid_argument;
  }
  if (image.format != hal::PixelFormat::bgra8 && image.format != hal::PixelFormat::rgba8) {
    return ErrorCode::unsupported_format;
  }

  GUID container_guid{};
  switch (options.format) {
    case hal::ImageEncodeFormat::png:
      container_guid = GUID_ContainerFormatPng;
      break;
    case hal::ImageEncodeFormat::jpeg:
      container_guid = GUID_ContainerFormatJpeg;
      break;
    case hal::ImageEncodeFormat::bmp:
      container_guid = GUID_ContainerFormatBmp;
      break;
    case hal::ImageEncodeFormat::yuv420p:
      return ErrorCode::unsupported_format;
  }

  ComScope com;
  if (!com.ok()) {
    return ErrorCode::encode_failed;
  }

  ComPtr<IWICImagingFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory.put()))) ||
      !factory) {
    return ErrorCode::encode_failed;
  }

  ComPtr<IStream> mem_stream;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem_stream.put())) || !mem_stream) {
    return ErrorCode::encode_failed;
  }

  ComPtr<IWICBitmapEncoder> encoder;
  if (FAILED(factory->CreateEncoder(container_guid, nullptr, encoder.put())) || !encoder) {
    return ErrorCode::unsupported_format;
  }
  if (FAILED(encoder->Initialize(mem_stream.ptr, WICBitmapEncoderNoCache))) {
    return ErrorCode::encode_failed;
  }

  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(encoder->CreateNewFrame(frame.put(), props.put())) || !frame) {
    return ErrorCode::encode_failed;
  }

  if (options.format == hal::ImageEncodeFormat::jpeg && props) {
    PROPBAG2 opt{};
    wchar_t name_buf[] = L"ImageQuality";
    opt.pstrName = name_buf;
    VARIANT val;
    VariantInit(&val);
    val.vt = VT_R4;
    val.fltVal = static_cast<float>(std::clamp(options.jpeg_quality, 1, 100)) / 100.0F;
    static_cast<void>(props->Write(1, &opt, &val));
    VariantClear(&val);
  }
  if (FAILED(frame->Initialize(props.ptr))) {
    return ErrorCode::encode_failed;
  }
  if (FAILED(frame->SetSize(image.width, image.height))) {
    return ErrorCode::encode_failed;
  }

  const std::uint32_t src_stride = image.stride > 0 ? image.stride : image.width * 4U;
  if (src_stride < image.width * 4U) {
    return ErrorCode::invalid_argument;
  }

  // 准备连续行缓冲：JPEG 使用 24bppBGR，PNG/BMP 使用 32bppBGRA。
  WICPixelFormatGUID dst_fmt =
      (options.format == hal::ImageEncodeFormat::jpeg) ? GUID_WICPixelFormat24bppBGR
                                                       : GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&dst_fmt))) {
    return ErrorCode::encode_failed;
  }

  const bool is_bgr24 = (dst_fmt == GUID_WICPixelFormat24bppBGR);
  const std::uint32_t bpp = is_bgr24 ? 3U : 4U;
  const std::uint32_t out_stride = image.width * bpp;
  std::vector<std::uint8_t> packed(static_cast<std::size_t>(out_stride) * image.height);
  const bool src_is_rgba = (image.format == hal::PixelFormat::rgba8);

  for (std::uint32_t y = 0; y < image.height; ++y) {
    const std::uint8_t* src_row = image.data + static_cast<std::size_t>(y) * src_stride;
    std::uint8_t* dst_row = packed.data() + static_cast<std::size_t>(y) * out_stride;
    if (!is_bgr24 && !src_is_rgba) {
      std::memcpy(dst_row, src_row, out_stride);
    } else {
      for (std::uint32_t x = 0; x < image.width; ++x) {
        const std::uint8_t b = src_is_rgba ? src_row[x * 4 + 2] : src_row[x * 4 + 0];
        const std::uint8_t g = src_row[x * 4 + 1];
        const std::uint8_t r = src_is_rgba ? src_row[x * 4 + 0] : src_row[x * 4 + 2];
        const std::uint8_t a = src_row[x * 4 + 3];
        dst_row[x * bpp + 0] = b;
        dst_row[x * bpp + 1] = g;
        dst_row[x * bpp + 2] = r;
        if (!is_bgr24) {
          dst_row[x * bpp + 3] = a;
        }
      }
    }
  }

  if (FAILED(frame->WritePixels(image.height, out_stride, static_cast<UINT>(packed.size()),
                                packed.data()))) {
    return ErrorCode::encode_failed;
  }
  if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
    return ErrorCode::encode_failed;
  }

  STATSTG stat{};
  if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME))) {
    return ErrorCode::encode_failed;
  }
  const auto total_size = static_cast<std::size_t>(stat.cbSize.QuadPart);
  std::vector<std::uint8_t> out(total_size);
  LARGE_INTEGER zero{};
  if (FAILED(mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr))) {
    return ErrorCode::encode_failed;
  }
  ULONG read_bytes = 0;
  if (total_size > 0 &&
      (FAILED(mem_stream->Read(out.data(), static_cast<ULONG>(total_size), &read_bytes)) ||
       read_bytes != total_size)) {
    return ErrorCode::encode_failed;
  }
  return out;
}

core::Status WicImageEncoder::encode_to_file(const hal::ImageInput& image, std::string_view path,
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

}  // namespace mediaflow::platform::windows
