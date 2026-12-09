#include "mediaflow/platform/common/cpu_renderer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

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
    storage->pixels.resize(static_cast<std::size_t>(descriptor.width) * descriptor.height * 4,
                           0);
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

struct Rgba {
  float red;
  float green;
  float blue;
  float alpha;
};

Rgba read_rgba(const hal::GpuTexture& texture, std::size_t index, float opacity) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(texture.native_texture);
  const float scale = 1.0F / 255.0F;
  if (texture.format == hal::PixelFormat::rgba8) {
    return {bytes[index] * scale, bytes[index + 1] * scale, bytes[index + 2] * scale,
            bytes[index + 3] * scale * opacity};
  }
  return {bytes[index + 2] * scale, bytes[index + 1] * scale, bytes[index] * scale,
          bytes[index + 3] * scale * opacity};
}

std::uint8_t to_byte(float value) noexcept {
  // clamp 后 +0.5 再截断，等价于非负数的 lround，但省掉 libm 调用。
  return static_cast<std::uint8_t>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F);
}

// 不透明像素直写：按源格式交换 R/B，跳过浮点读取与混合。
void write_bgra_from(std::uint8_t* destination, const std::uint8_t* source,
                     bool source_is_rgba) noexcept {
  if (source_is_rgba) {
    destination[0] = source[2];
    destination[1] = source[1];
    destination[2] = source[0];
  } else {
    destination[0] = source[0];
    destination[1] = source[1];
    destination[2] = source[2];
  }
  destination[3] = 255;
}

void write_bgra(std::uint8_t* destination, const Rgba& color) noexcept {
  destination[0] = to_byte(color.blue);
  destination[1] = to_byte(color.green);
  destination[2] = to_byte(color.red);
  destination[3] = 255;
}

Rgba blend(Rgba destination, const Rgba& source, hal::BlendMode mode) noexcept {
  const float inverse = 1.0F - source.alpha;
  switch (mode) {
    case hal::BlendMode::add:
      return {std::min(1.0F, destination.red + source.red * source.alpha),
              std::min(1.0F, destination.green + source.green * source.alpha),
              std::min(1.0F, destination.blue + source.blue * source.alpha), 1.0F};
    case hal::BlendMode::multiply:
      return {destination.red * (inverse + source.red * source.alpha),
              destination.green * (inverse + source.green * source.alpha),
              destination.blue * (inverse + source.blue * source.alpha), 1.0F};
    case hal::BlendMode::source_over:
    default:
      return {source.red * source.alpha + destination.red * inverse,
              source.green * source.alpha + destination.green * inverse,
              source.blue * source.alpha + destination.blue * inverse, 1.0F};
  }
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

  const hal::TextureDescriptor descriptor{external.kind, external.format, external.width,
                                          external.height};
  core::BufferHandle handle = texture_pool(descriptor).acquire();
  if (!handle.valid()) {
    return core::ErrorCode::render_failed;
  }
  auto* storage = handle.as<DesktopTexture>();
  storage->texture.native_texture = external.native_handle;
  storage->texture.completion_fence = 0;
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
  {
    // BGRA 不透明黑底：一次 4 字节模式填充，替代逐字节清零再逐像素写 alpha。
    auto* words = reinterpret_cast<std::uint32_t*>(output_pixels);
    std::fill_n(words, output_width * output_height, 0xFF000000U);
  }

  std::vector<std::int32_t> columns;
  for (const hal::RenderLayer& layer : request.layers) {
    if (!layer.texture.valid() || layer.opacity <= 0.0F) {
      continue;
    }
    const auto* source = layer.texture.as<hal::GpuTexture>();
    const float scale_x = layer.transform[0];
    const float scale_y = layer.transform[5];
    const float translate_x = layer.transform[12];
    const float translate_y = layer.transform[13];
    const float opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
    const bool source_is_rgba = source->format == hal::PixelFormat::rgba8;
    const auto* source_pixels = static_cast<const std::uint8_t*>(source->native_texture);
    const std::size_t source_width = source->width;
    const std::size_t source_height = source->height;

    // A) 单位缩放 + 整数平移 + 不透明 source_over：逐行直写，不做浮点混合。
    if (layer.blend == hal::BlendMode::source_over && opacity >= 1.0F &&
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
      for (std::int64_t y = y_begin; y < y_end; ++y) {
        const std::size_t source_row =
            static_cast<std::size_t>(y - offset_y) * source_width;
        const std::size_t output_row = static_cast<std::size_t>(y) * output_width;
        for (std::int64_t x = x_begin; x < x_end; ++x) {
          const std::size_t source_index =
              (source_row + static_cast<std::size_t>(x - offset_x)) * 4;
          const std::size_t output_index =
              (output_row + static_cast<std::size_t>(x)) * 4;
          const std::uint8_t* pixel = source_pixels + source_index;
          if (pixel[3] == 255) {
            write_bgra_from(output_pixels + output_index, pixel, source_is_rgba);
          } else {
            const Rgba source_color = read_rgba(*source, source_index, 1.0F);
            const Rgba destination_color =
                read_rgba(output->texture, output_index, 1.0F);
            write_bgra(output_pixels + output_index,
                       blend(destination_color, source_color, layer.blend));
          }
        }
      }
      continue;
    }

    // B) 通用缩放：行映射逐行算一次，列映射每层只算一次，内层不再除法/floor。
    columns.resize(output_width);
    for (std::size_t x = 0; x < output_width; ++x) {
      columns[x] = static_cast<std::int32_t>(std::floor(
          (static_cast<float>(x) + 0.5F - translate_x) / scale_x));
    }
    for (std::size_t y = 0; y < output_height; ++y) {
      const auto source_y = static_cast<std::int64_t>(std::floor(
          (static_cast<float>(y) + 0.5F - translate_y) / scale_y));
      if (source_y < 0 || source_y >= static_cast<std::int64_t>(source_height)) {
        continue;
      }
      const std::size_t source_row = static_cast<std::size_t>(source_y) * source_width;
      const std::size_t output_row = y * output_width;
      for (std::size_t x = 0; x < output_width; ++x) {
        const std::int32_t source_x = columns[x];
        if (source_x < 0 || source_x >= static_cast<std::int32_t>(source_width)) {
          continue;
        }
        const std::size_t source_index =
            (source_row + static_cast<std::size_t>(source_x)) * 4;
        const std::size_t output_index = (output_row + x) * 4;
        const std::uint8_t* pixel = source_pixels + source_index;
        // 不透明像素跳过读目标与混合，直接写。
        if (opacity >= 1.0F && layer.blend == hal::BlendMode::source_over &&
            pixel[3] == 255) {
          write_bgra_from(output_pixels + output_index, pixel, source_is_rgba);
        } else {
          const Rgba source_color = read_rgba(*source, source_index, opacity);
          const Rgba destination_color =
              read_rgba(output->texture, output_index, 1.0F);
          write_bgra(output_pixels + output_index,
                     blend(destination_color, source_color, layer.blend));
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
