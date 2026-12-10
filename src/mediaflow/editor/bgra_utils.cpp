// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/bgra_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "mediaflow/ffmpeg/soft_image_encoder.hpp"

namespace mediaflow::editor::detail {

void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         FillMode fill_mode) noexcept {
  const PresentMapping m = compute_present_mapping(src_w, src_h, dst_w, dst_h, fill_mode);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  if (m.dst.x > 0 || m.dst.y > 0 || m.dst.width < dst_w || m.dst.height < dst_h) {
    std::fill_n(dst_u32, static_cast<std::size_t>(dst_w) * dst_h, 0xFF000000U);
  }
  if (m.src.width == 0 || m.src.height == 0 || m.dst.width == 0 || m.dst.height == 0) {
    return;
  }

  const float scale_x = static_cast<float>(m.src.width) / static_cast<float>(m.dst.width);
  const float scale_y = static_cast<float>(m.src.height) / static_cast<float>(m.dst.height);
  const float src_x0 = static_cast<float>(m.src.x);
  const float src_y0 = static_cast<float>(m.src.y);
  const float max_x = static_cast<float>(src_w - 1U);
  const float max_y = static_cast<float>(src_h - 1U);

  for (std::uint32_t dy = 0; dy < m.dst.height; ++dy) {
    const float sy = std::clamp(src_y0 + (static_cast<float>(dy) + 0.5F) * scale_y - 0.5F,
                                0.0F, max_y);
    const auto y0 = static_cast<std::uint32_t>(sy);
    const std::uint32_t y1 = std::min(y0 + 1U, src_h - 1U);
    const float fy = sy - static_cast<float>(y0);
    const auto wy1 = static_cast<std::uint32_t>(fy * 256.0F + 0.5F);
    const std::uint32_t wy0 = 256U - wy1;

    const std::uint8_t* row0 = src + static_cast<std::size_t>(y0) * src_w * 4U;
    const std::uint8_t* row1 = src + static_cast<std::size_t>(y1) * src_w * 4U;
    std::uint8_t* dst_row =
        dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4U;

    for (std::uint32_t dx = 0; dx < m.dst.width; ++dx) {
      const float sx = std::clamp(src_x0 + (static_cast<float>(dx) + 0.5F) * scale_x - 0.5F,
                                  0.0F, max_x);
      const auto x0 = static_cast<std::uint32_t>(sx);
      const std::uint32_t x1 = std::min(x0 + 1U, src_w - 1U);
      const float fx = sx - static_cast<float>(x0);
      const auto wx1 = static_cast<std::uint32_t>(fx * 256.0F + 0.5F);
      const std::uint32_t wx0 = 256U - wx1;

      const std::uint8_t* p00 = row0 + static_cast<std::size_t>(x0) * 4U;
      const std::uint8_t* p01 = row0 + static_cast<std::size_t>(x1) * 4U;
      const std::uint8_t* p10 = row1 + static_cast<std::size_t>(x0) * 4U;
      const std::uint8_t* p11 = row1 + static_cast<std::size_t>(x1) * 4U;
      std::uint8_t* out = dst_row + static_cast<std::size_t>(dx) * 4U;

      for (int c = 0; c < 4; ++c) {
        const std::uint32_t top = p00[c] * wx0 + p01[c] * wx1;
        const std::uint32_t bot = p10[c] * wx0 + p11[c] * wx1;
        out[c] = static_cast<std::uint8_t>((top * wy0 + bot * wy1 + 32768U) >> 16);
      }
    }
  }
}

std::string image_format_extension(hal::ImageEncodeFormat fmt) {
  switch (fmt) {
    case hal::ImageEncodeFormat::png:
      return ".png";
    case hal::ImageEncodeFormat::jpeg:
      return ".jpg";
    case hal::ImageEncodeFormat::bmp:
      return ".bmp";
    case hal::ImageEncodeFormat::yuv420p:
      return ".yuv";
  }
  return ".png";
}

std::vector<std::unique_ptr<hal::IImageEncoder>> create_image_encoders(
    const core::BackendRegistry* registry, std::string_view preferred) {
  std::vector<std::unique_ptr<hal::IImageEncoder>> encoders;
  auto try_add = [&](std::string_view name) {
    if (registry == nullptr || name.empty()) {
      return;
    }
    core::Expected<std::unique_ptr<core::Backend>> created =
        registry->create(core::BackendKind::image_encoder, name);
    if (!created || !created.value()) {
      return;
    }
    auto* raw = dynamic_cast<hal::IImageEncoder*>(created.value().get());
    if (raw == nullptr) {
      return;
    }
    created.value().release();
    encoders.emplace_back(raw);
  };

  if (!preferred.empty()) {
    try_add(preferred);
  }
  if (registry != nullptr) {
    for (const core::BackendInfo& info : registry->available(core::BackendKind::image_encoder)) {
      if (info.name == preferred) {
        continue;
      }
      try_add(info.name);
    }
  }
  encoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageEncoder>());
  return encoders;
}

core::Status encode_image_to_file(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const hal::ImageInput& input, std::string_view output_path,
    const hal::ImageEncodeOptions& options) {
  core::Status last_error = core::ErrorCode::unsupported_format;
  for (const auto& enc : encoders) {
    if (!enc) {
      continue;
    }
    const core::Status st = enc->encode_to_file(input, output_path, options);
    if (st.ok()) {
      return {};
    }
    last_error = st;
    if (st.error() != core::ErrorCode::unsupported_format) {
      return st;
    }
  }
  return last_error;
}

}  // namespace mediaflow::editor::detail
