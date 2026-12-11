// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/common/cpu_renderer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mediaflow/pipeline/simd/pixel_kernels.hpp"

namespace mediaflow::platform::common {
namespace {

struct DesktopTexture {
  hal::GpuTexture texture;
  std::vector<std::uint8_t> pixels;
  core::FrameRef owner;
};

core::BufferTraits texture_traits(const hal::TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [descriptor]() -> void* {
    auto* storage = new DesktopTexture{};
    storage->pixels.resize(static_cast<std::size_t>(descriptor.width) * descriptor.height * 4, 0);
    storage->texture.native_texture = storage->pixels.data();
    storage->texture.completion_fence = 0;
    storage->texture.width = descriptor.width;
    storage->texture.height = descriptor.height;
    storage->texture.format = descriptor.format;
    storage->texture.kind = descriptor.kind;
    return storage;
  };
  traits.destroy = [](void* payload) { delete static_cast<DesktopTexture*>(payload); };
  traits.payload_size = 0;
  return traits;
}

core::BufferTraits imported_texture_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new DesktopTexture{}; };
  traits.destroy = [](void* payload) { delete static_cast<DesktopTexture*>(payload); };
  traits.reset = [](void* payload) {
    auto* storage = static_cast<DesktopTexture*>(payload);
    storage->texture.native_texture = nullptr;
    storage->owner.reset();
  };
  traits.payload_size = 0;
  return traits;
}

constexpr std::array<hal::PixelFormat, 2> kOutputFormats{
    hal::PixelFormat::bgra8, hal::PixelFormat::rgba8};
constexpr std::array<hal::TransferFunction, 2> kTransferFunctions{
    hal::TransferFunction::sdr, hal::TransferFunction::srgb};
constexpr std::uint32_t kMaxTextureSize = 8192;
constexpr std::uint32_t kMaxLayerCount = 64;

template <typename T, std::size_t N>
bool contains(const std::array<T, N>& values, T value) noexcept {
  return std::find(values.begin(), values.end(), value) != values.end();
}

inline std::uint32_t swap_rb_u32(std::uint32_t px) noexcept {
  return (px & 0xFF00FF00U) | ((px & 0x000000FFU) << 16) | ((px & 0x00FF0000U) >> 16);
}

}  // namespace

core::SerialExecutor& DesktopGpuContext::executor() noexcept { return strand_; }

core::FrameBufferPool& DesktopGpuContext::texture_pool(
    const hal::TextureDescriptor& descriptor) {
  for (Entry& entry : pools_) {
    if (entry.descriptor == descriptor) {
      return *entry.pool;
    }
  }
  pools_.push_back(
      Entry{descriptor, std::make_unique<core::FrameBufferPool>(texture_traits(descriptor))});
  return *pools_.back().pool;
}

core::Expected<hal::ImportedTexture> DesktopGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (external.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }

  if (!imported_pool_) {
    imported_pool_ = std::make_unique<core::FrameBufferPool>(imported_texture_traits(), 32);
  }
  core::BufferHandle handle = imported_pool_->acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  auto* storage = handle.as<DesktopTexture>();
  storage->texture.native_texture = external.native_handle;
  storage->texture.completion_fence = 0;
  storage->texture.width = external.width;
  storage->texture.height = external.height;
  storage->texture.format = external.format;
  storage->texture.kind = external.kind;
  storage->texture.color = external.color;
  storage->owner = external.owner;

  hal::ImportedTexture imported;
  imported.frame = core::FrameRef(std::move(handle));
  imported.completion_fence = 0;
  return imported;
}

hal::RendererCapabilities DesktopCpuRenderer::query_capabilities() const noexcept {
  return hal::RendererCapabilities{
      .max_texture_width = kMaxTextureSize,
      .max_texture_height = kMaxTextureSize,
      .max_layer_count = kMaxLayerCount,
      .supported_output_formats = std::span<const hal::PixelFormat>(
          kOutputFormats.data(), kOutputFormats.size()),
      .supported_transfer_functions = std::span<const hal::TransferFunction>(
          kTransferFunctions.data(), kTransferFunctions.size()),
  };
}

core::Status DesktopCpuRenderer::configure(const hal::RendererConfig& config) {
  if (config.output.width == 0 || config.output.height == 0 ||
      config.output.format == hal::PixelFormat::unknown) {
    return core::ErrorCode::invalid_argument;
  }
  if (config.output.width > kMaxTextureSize || config.output.height > kMaxTextureSize) {
    return core::ErrorCode::invalid_argument;
  }
  if (!contains(kOutputFormats, config.output.format) ||
      config.output.kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (config.output_color.transfer != hal::TransferFunction::unspecified &&
      !contains(kTransferFunctions, config.output_color.transfer)) {
    return core::ErrorCode::unsupported_format;
  }

  config_ = config;
  // GDI 与呈现层统一消费 BGRA；rgba8 配置表示接受 RGBA 输入/请求，不改变输出布局。
  config_.output.format = hal::PixelFormat::bgra8;
  configured_ = true;
  return {};
}

core::Task<core::Expected<hal::RenderResult>> DesktopCpuRenderer::render(
    const hal::RenderRequest& request, const core::VideoToken& token) {
  if (!configured_) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::not_ready);
  }
  if (token.cancelled()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::cancelled);
  }
  if (request.layers.size() > kMaxLayerCount) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
  }
  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid()) {
      continue;
    }
    const auto* texture = layer.texture.as<hal::GpuTexture>();
    if (texture == nullptr) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
    }
    if (texture->kind != hal::TextureKind::cpu_buffer ||
        !contains(kOutputFormats, texture->format)) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::unsupported_format);
    }
    if (texture->native_texture == nullptr || texture->width == 0 || texture->height == 0 ||
        layer.transform[0] <= 0.0F || layer.transform[5] <= 0.0F) {
      co_return core::Expected<hal::RenderResult>(core::ErrorCode::invalid_argument);
    }
  }

  const auto started = std::chrono::steady_clock::now();
  core::BufferHandle handle = context_.texture_pool(config_.output).acquire();
  if (!handle.valid()) {
    co_return core::Expected<hal::RenderResult>(core::ErrorCode::render_failed);
  }
  auto* output = handle.as<DesktopTexture>();
  output->texture.native_texture = output->pixels.data();
  output->texture.completion_fence = 0;
  output->texture.color = config_.output_color;

  const std::size_t output_width = config_.output.width;
  const std::size_t output_height = config_.output.height;
  auto* output_pixels = output->pixels.data();

  // 首有效层 1:1 铺满整个画布时直接覆盖写整帧，跳过整画布冗余清黑。
  std::size_t first_active = request.layers.size();
  bool skip_initial_clear = false;
  for (std::size_t i = 0; i < request.layers.size(); ++i) {
    const hal::RenderLayer& layer = request.layers[i];
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    first_active = i;
    const auto* source = layer.texture.as<hal::GpuTexture>();
    if (layer.blend == hal::BlendMode::source_over && layer.opacity >= 1.0F &&
        layer.transform[0] == 1.0F && layer.transform[5] == 1.0F &&
        layer.transform[12] == 0.0F && layer.transform[13] == 0.0F &&
        source->width >= output_width && source->height >= output_height) {
      skip_initial_clear = true;
    }
    break;
  }

  if (!skip_initial_clear) {
    auto* words = reinterpret_cast<std::uint32_t*>(output_pixels);
    std::fill_n(words, output_width * output_height, 0xFF000000U);
  }

  std::vector<std::int32_t> columns;
  for (std::size_t layer_index = 0; layer_index < request.layers.size(); ++layer_index) {
    const hal::RenderLayer& layer = request.layers[layer_index];
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const bool dst_is_black = skip_initial_clear && (layer_index == first_active);
    const auto* source = layer.texture.as<hal::GpuTexture>();
    const float scale_x = layer.transform[0];
    const float scale_y = layer.transform[5];
    const float translate_x = layer.transform[12];
    const float translate_y = layer.transform[13];
    const float opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    const std::uint32_t opacity_u8 = static_cast<std::uint32_t>(std::lround(opacity * 255.0F));
    const bool source_is_rgba = source->format == hal::PixelFormat::rgba8;
    const auto* source_pixels = static_cast<const std::uint8_t*>(source->native_texture);
    const std::size_t source_width = source->width;
    const std::size_t source_height = source->height;

    // A) 单位缩放 + 整数平移 + 不透明 source_over：委托隔离的 SIMD 行内核直写/换通道。
    if (layer.blend == hal::BlendMode::source_over && opacity_u8 == 255U &&
        scale_x == 1.0F && scale_y == 1.0F &&
        translate_x == std::floor(translate_x) &&
        translate_y == std::floor(translate_y)) {
      const auto offset_x = static_cast<std::int64_t>(translate_x);
      const auto offset_y = static_cast<std::int64_t>(translate_y);
      const std::int64_t x_begin = std::max<std::int64_t>(0, offset_x);
      const std::int64_t x_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_width),
          offset_x + static_cast<std::int64_t>(source_width));
      const std::int64_t y_begin = std::max<std::int64_t>(0, offset_y);
      const std::int64_t y_end = std::min<std::int64_t>(
          static_cast<std::int64_t>(output_height),
          offset_y + static_cast<std::int64_t>(source_height));
      if (x_begin < x_end && y_begin < y_end) {
        const std::size_t row_pixels = static_cast<std::size_t>(x_end - x_begin);
        const std::size_t src_x_off = static_cast<std::size_t>(x_begin - offset_x);
        const std::size_t dst_x_off = static_cast<std::size_t>(x_begin);
        for (std::int64_t y = y_begin; y < y_end; ++y) {
          const std::size_t src_row = static_cast<std::size_t>(y - offset_y) * source_width;
          const std::size_t dst_row = static_cast<std::size_t>(y) * output_width;
          pipeline::simd::blit_row_1to1_source_over(
              output_pixels + (dst_row + dst_x_off) * 4,
              source_pixels + (src_row + src_x_off) * 4, row_pixels, source_is_rgba, dst_is_black);
        }
      }
      continue;
    }

    // B) 通用缩放/混合：精确裁剪有效包围盒 [x_begin, x_end)，避免遍历画布空白区。
    columns.resize(output_width);
    std::size_t x_begin = output_width;
    std::size_t x_end = 0;
    const auto src_w_i32 = static_cast<std::int32_t>(source_width);
    const float inv_scale_x = 1.0F / scale_x;
    for (std::size_t x = 0; x < output_width; ++x) {
      const auto sx = static_cast<std::int32_t>(
          std::floor((static_cast<float>(x) + 0.5F - translate_x) * inv_scale_x));
      columns[x] = sx;
      if (sx >= 0 && sx < src_w_i32) {
        if (x_begin == output_width) {
          x_begin = x;
        }
        x_end = x + 1;
      }
    }
    if (x_begin >= x_end) {
      continue;
    }

    const bool fast_opaque = (opacity_u8 == 255U && layer.blend == hal::BlendMode::source_over);
    const float inv_scale_y = 1.0F / scale_y;
    const auto src_h_i64 = static_cast<std::int64_t>(source_height);
    for (std::size_t y = 0; y < output_height; ++y) {
      const auto source_y = static_cast<std::int64_t>(
          std::floor((static_cast<float>(y) + 0.5F - translate_y) * inv_scale_y));
      if (source_y < 0 || source_y >= src_h_i64) {
        continue;
      }
      const std::uint8_t* src_row_bytes =
          source_pixels + static_cast<std::size_t>(source_y) * source_width * 4;
      std::uint8_t* dst_row_bytes = output_pixels + y * output_width * 4;

      if (fast_opaque) {
        const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(src_row_bytes);
        auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst_row_bytes);
        if (!source_is_rgba) {
          for (std::size_t x = x_begin; x < x_end; ++x) {
            const std::uint32_t px = src_u32[columns[x]];
            if (px >= 0xFF000000U) {
              dst_u32[x] = px;
            } else {
              pipeline::simd::blend_pixel_bgra(
                  dst_row_bytes + x * 4,
                  src_row_bytes + static_cast<std::size_t>(columns[x]) * 4, false, 255U,
                  hal::BlendMode::source_over, dst_is_black);
            }
          }
        } else {
          for (std::size_t x = x_begin; x < x_end; ++x) {
            const std::uint32_t px = src_u32[columns[x]];
            if (px >= 0xFF000000U) {
              dst_u32[x] = swap_rb_u32(px);
            } else {
              pipeline::simd::blend_pixel_bgra(
                  dst_row_bytes + x * 4,
                  src_row_bytes + static_cast<std::size_t>(columns[x]) * 4, true, 255U,
                  hal::BlendMode::source_over, dst_is_black);
            }
          }
        }
      } else {
        for (std::size_t x = x_begin; x < x_end; ++x) {
          pipeline::simd::blend_pixel_bgra(
              dst_row_bytes + x * 4,
              src_row_bytes + static_cast<std::size_t>(columns[x]) * 4, source_is_rgba,
              opacity_u8, layer.blend, dst_is_black);
        }
      }
    }
  }

  hal::RenderResult result;
  result.frame = core::FrameRef(std::move(handle));
  result.completion_fence = 0;
  result.render_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started);
  latency_ = result.render_latency;
  co_return result;
}

}  // namespace mediaflow::platform::common
