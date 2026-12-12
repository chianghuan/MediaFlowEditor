// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/metal_gpu_context.hpp"

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/platform/apple/cv_pixel_buffer_box.hpp"

namespace mediaflow::platform::apple {
namespace {

// 必须以 hal::GpuTexture 为首成员，保证 FrameRef::as<hal::GpuTexture>() 合法可用。
struct MetalTextureStorage {
  hal::GpuTexture texture{};
  std::size_t plane_count = 0;
  std::array<id<MTLTexture>, 3> planes{nil, nil, nil};
  // 零拷贝 CVPixelBuffer 导入时持有 CVMetalTextureRef，复位/归还池时显式 CFRelease。
  std::array<CVMetalTextureRef, 2> cv_textures{nullptr, nullptr};
  // 仅 cpu_buffer 形态（导出/抓帧/单测）使用；native_texture 形态下为空。
  std::vector<std::uint8_t> cpu_pixels;
  core::FrameRef owner;

  void release_cv_textures() noexcept {
    for (CVMetalTextureRef& ref : cv_textures) {
      if (ref != nullptr) {
        CFRelease(ref);
        ref = nullptr;
      }
    }
  }

  ~MetalTextureStorage() {
    release_cv_textures();
    for (std::size_t i = 0; i < planes.size(); ++i) {
      planes[i] = nil;
    }
  }
};

MTLPixelFormat mtl_pixel_format_for_single_plane(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::rgba8:
      return MTLPixelFormatRGBA8Unorm;
    case hal::PixelFormat::bgra8:
      return MTLPixelFormatBGRA8Unorm;
    case hal::PixelFormat::rgba16f:
      return MTLPixelFormatRGBA16Float;
    case hal::PixelFormat::rgb10a2:
      return MTLPixelFormatRGB10A2Unorm;
    default:
      return MTLPixelFormatInvalid;
  }
}

id<MTLTexture> make_2d_texture(id<MTLDevice> device, MTLPixelFormat fmt, std::uint32_t width,
                               std::uint32_t height, MTLTextureUsage usage) {
  MTLTextureDescriptor* desc =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                         width:width
                                                        height:height
                                                     mipmapped:NO];
  desc.storageMode = MTLStorageModeShared;
  desc.usage = usage;
  return [device newTextureWithDescriptor:desc];
}

core::BufferTraits pool_texture_traits(id<MTLDevice> device,
                                       const hal::TextureDescriptor& descriptor) {
  core::BufferTraits traits;
  traits.create = [device, descriptor]() -> void* {
    @autoreleasepool {
      auto* storage = new MetalTextureStorage{};
      storage->texture.completion_fence = 0;
      storage->texture.width = descriptor.width;
      storage->texture.height = descriptor.height;
      storage->texture.format = descriptor.format;
      storage->texture.kind = descriptor.kind;

      const MTLTextureUsage usage =
          (descriptor.format == hal::PixelFormat::nv12 ||
           descriptor.format == hal::PixelFormat::yuv420p)
              ? MTLTextureUsageShaderRead
              : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);

      if (descriptor.format == hal::PixelFormat::nv12) {
        const std::uint32_t cw = (descriptor.width + 1U) / 2U;
        const std::uint32_t ch = (descriptor.height + 1U) / 2U;
        storage->planes[0] =
            make_2d_texture(device, MTLPixelFormatR8Unorm, descriptor.width, descriptor.height,
                            usage);
        storage->planes[1] = make_2d_texture(device, MTLPixelFormatRG8Unorm, cw, ch, usage);
        storage->plane_count = 2;
      } else if (descriptor.format == hal::PixelFormat::yuv420p) {
        const std::uint32_t cw = (descriptor.width + 1U) / 2U;
        const std::uint32_t ch = (descriptor.height + 1U) / 2U;
        storage->planes[0] =
            make_2d_texture(device, MTLPixelFormatR8Unorm, descriptor.width, descriptor.height,
                            usage);
        storage->planes[1] = make_2d_texture(device, MTLPixelFormatR8Unorm, cw, ch, usage);
        storage->planes[2] = make_2d_texture(device, MTLPixelFormatR8Unorm, cw, ch, usage);
        storage->plane_count = 3;
      } else {
        const MTLPixelFormat mtl_fmt = mtl_pixel_format_for_single_plane(descriptor.format);
        if (mtl_fmt != MTLPixelFormatInvalid) {
          storage->planes[0] =
              make_2d_texture(device, mtl_fmt, descriptor.width, descriptor.height, usage);
          storage->plane_count = 1;
        }
      }

      if (descriptor.kind == hal::TextureKind::cpu_buffer) {
        storage->cpu_pixels.resize(
            static_cast<std::size_t>(descriptor.width) * descriptor.height * 4U, 0);
        storage->texture.native_texture = storage->cpu_pixels.data();
      } else {
        storage->texture.native_texture = (__bridge const void*)storage->planes[0];
      }
      return storage;
    }
  };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete static_cast<MetalTextureStorage*>(payload);
    }
  };
  traits.reset = [](void* payload) {
    @autoreleasepool {
      auto* storage = static_cast<MetalTextureStorage*>(payload);
      storage->release_cv_textures();
      storage->owner.reset();
    }
  };
  traits.payload_size = 0;
  return traits;
}

core::BufferTraits imported_cv_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new MetalTextureStorage{}; };
  traits.destroy = [](void* payload) {
    @autoreleasepool {
      delete static_cast<MetalTextureStorage*>(payload);
    }
  };
  traits.reset = [](void* payload) {
    @autoreleasepool {
      auto* storage = static_cast<MetalTextureStorage*>(payload);
      storage->release_cv_textures();
      for (std::size_t i = 0; i < storage->planes.size(); ++i) {
        storage->planes[i] = nil;
      }
      storage->plane_count = 0;
      storage->texture.native_texture = nullptr;
      storage->owner.reset();
    }
  };
  traits.payload_size = 0;
  return traits;
}

id<MTLDevice> shared_metal_device() noexcept {
  static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  return device;
}

}  // namespace

struct MetalGpuContext::Impl {
  struct PoolEntry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  Impl() : gpu_pool(1, "mf-metal-gpu"), strand(gpu_pool) {
    @autoreleasepool {
      device = shared_metal_device();
      if (device != nil) {
        command_queue = [device newCommandQueue];
        if ([device respondsToSelector:@selector(newSharedEvent)]) {
          shared_event = [device newSharedEvent];
        }
        if (command_queue != nil) {
          CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &cv_cache);
        }
      }
    }
  }

  ~Impl() {
    clear_pools();
    @autoreleasepool {
      if (cv_cache != nullptr) {
        CVMetalTextureCacheFlush(cv_cache, 0);
        CFRelease(cv_cache);
        cv_cache = nullptr;
      }
      shared_event = nil;
      command_queue = nil;
      device = nil;
    }
  }

  void clear_pools() noexcept {
    std::lock_guard<std::mutex> lock(pools_mutex);
    pools.clear();
    imported_cv_pool.reset();
    if (cv_cache != nullptr) {
      CVMetalTextureCacheFlush(cv_cache, 0);
    }
  }

  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) {
    std::lock_guard<std::mutex> lock(pools_mutex);
    for (PoolEntry& entry : pools) {
      if (entry.descriptor == descriptor) {
        return *entry.pool;
      }
    }
    pools.push_back(PoolEntry{
        descriptor,
        std::make_unique<core::FrameBufferPool>(pool_texture_traits(device, descriptor), 16)});
    return *pools.back().pool;
  }

  core::ThreadPoolExecutor gpu_pool;
  core::SerialExecutor strand;
  id<MTLDevice> device = nil;
  id<MTLCommandQueue> command_queue = nil;
  id<MTLSharedEvent> shared_event = nil;
  // 提交序号在所有 GPU 提交点共享，必须单调且与 commit 顺序一致。
  std::atomic<std::uint64_t> timeline_value{0};
  CVMetalTextureCacheRef cv_cache = nullptr;
  std::mutex pools_mutex;
  std::vector<PoolEntry> pools;
  std::unique_ptr<core::FrameBufferPool> imported_cv_pool;
};

MetalGpuContext::MetalGpuContext() : impl_(std::make_unique<Impl>()) {}

MetalGpuContext::~MetalGpuContext() = default;

bool MetalGpuContext::valid() const noexcept {
  return impl_ != nullptr && impl_->device != nil && impl_->command_queue != nil;
}

core::SerialExecutor& MetalGpuContext::executor() noexcept { return impl_->strand; }

core::FrameBufferPool& MetalGpuContext::texture_pool(const hal::TextureDescriptor& descriptor) {
  return impl_->texture_pool(descriptor);
}

core::Expected<hal::ImportedTexture> MetalGpuContext::import_texture(
    const hal::ExternalTexture& external) {
  if (!valid()) {
    return core::ErrorCode::not_ready;
  }
  if (external.native_handle == nullptr || external.width == 0 || external.height == 0) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    // 路径 1：零拷贝导入 CVPixelBufferRef（VideoToolbox 硬解直通 Metal）。
    if (external.kind == hal::TextureKind::platform_buffer) {
      if (impl_->cv_cache == nullptr || external.format != hal::PixelFormat::nv12) {
        return core::ErrorCode::unsupported_format;
      }
      const auto* box = static_cast<const CvPixelBufferBox*>(external.native_handle);
      CVPixelBufferRef pixel_buffer = box != nullptr ? box->pixel_buffer : nullptr;
      if (pixel_buffer == nullptr || !CVPixelBufferIsPlanar(pixel_buffer) ||
          CVPixelBufferGetPlaneCount(pixel_buffer) < 2) {
        return core::ErrorCode::unsupported_format;
      }

      const std::size_t y_w = CVPixelBufferGetWidthOfPlane(pixel_buffer, 0);
      const std::size_t y_h = CVPixelBufferGetHeightOfPlane(pixel_buffer, 0);
      const std::size_t uv_w = CVPixelBufferGetWidthOfPlane(pixel_buffer, 1);
      const std::size_t uv_h = CVPixelBufferGetHeightOfPlane(pixel_buffer, 1);

      CVMetalTextureRef cv_y = nullptr;
      CVMetalTextureRef cv_uv = nullptr;
      const CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->cv_cache, pixel_buffer, nullptr, MTLPixelFormatR8Unorm, y_w,
          y_h, 0, &cv_y);
      if (r0 != kCVReturnSuccess || cv_y == nullptr) {
        return core::ErrorCode::render_failed;
      }
      const CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, impl_->cv_cache, pixel_buffer, nullptr, MTLPixelFormatRG8Unorm, uv_w,
          uv_h, 1, &cv_uv);
      if (r1 != kCVReturnSuccess || cv_uv == nullptr) {
        CFRelease(cv_y);
        return core::ErrorCode::render_failed;
      }

      core::BufferHandle handle;
      {
        std::lock_guard<std::mutex> lock(impl_->pools_mutex);
        if (!impl_->imported_cv_pool) {
          impl_->imported_cv_pool =
              std::make_unique<core::FrameBufferPool>(imported_cv_traits(), 32);
        }
        handle = impl_->imported_cv_pool->acquire();
      }
      if (!handle.valid()) {
        CFRelease(cv_y);
        CFRelease(cv_uv);
        return core::ErrorCode::render_failed;
      }

      auto* storage = handle.as<MetalTextureStorage>();
      storage->cv_textures[0] = cv_y;
      storage->cv_textures[1] = cv_uv;
      storage->planes[0] = CVMetalTextureGetTexture(cv_y);
      storage->planes[1] = CVMetalTextureGetTexture(cv_uv);
      storage->planes[2] = nil;
      storage->plane_count = 2;
      storage->owner = external.owner;
      storage->texture.native_texture = (__bridge const void*)storage->planes[0];
      storage->texture.completion_fence = 0;
      storage->texture.width = static_cast<std::uint32_t>(y_w);
      storage->texture.height = static_cast<std::uint32_t>(y_h);
      storage->texture.format = hal::PixelFormat::nv12;
      storage->texture.kind = hal::TextureKind::native_texture;
      storage->texture.color = external.color;
      return hal::ImportedTexture{core::FrameRef(std::move(handle)), 0};
    }

    // 路径 2：CPU 紧致平面缓冲上传至 UMA MTLStorageModeShared 池化纹理。
    if (external.kind == hal::TextureKind::cpu_buffer) {
      if (external.format != hal::PixelFormat::nv12 &&
          external.format != hal::PixelFormat::yuv420p &&
          external.format != hal::PixelFormat::bgra8 &&
          external.format != hal::PixelFormat::rgba8) {
        return core::ErrorCode::unsupported_format;
      }

      const hal::TextureDescriptor desc{hal::TextureKind::native_texture, external.format,
                                        external.width, external.height};
      core::BufferHandle handle = texture_pool(desc).acquire();
      if (!handle.valid()) {
        return core::ErrorCode::render_failed;
      }

      auto* storage = handle.as<MetalTextureStorage>();
      const auto* src = static_cast<const std::uint8_t*>(external.native_handle);
      const std::uint32_t w = external.width;
      const std::uint32_t h = external.height;

      if (external.format == hal::PixelFormat::nv12) {
        if (storage->planes[0] == nil || storage->planes[1] == nil) {
          return core::ErrorCode::render_failed;
        }
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:w];
        const std::uint32_t cw = (w + 1U) / 2U;
        const std::uint32_t ch = (h + 1U) / 2U;
        const std::uint8_t* uv = src + static_cast<std::size_t>(w) * h;
        [storage->planes[1] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:uv
                              bytesPerRow:static_cast<std::size_t>(cw) * 2U];
      } else if (external.format == hal::PixelFormat::yuv420p) {
        if (storage->planes[0] == nil || storage->planes[1] == nil || storage->planes[2] == nil) {
          return core::ErrorCode::render_failed;
        }
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:w];
        const std::uint32_t cw = (w + 1U) / 2U;
        const std::uint32_t ch = (h + 1U) / 2U;
        const std::size_t y_bytes = static_cast<std::size_t>(w) * h;
        const std::size_t c_bytes = static_cast<std::size_t>(cw) * ch;
        [storage->planes[1] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:src + y_bytes
                              bytesPerRow:cw];
        [storage->planes[2] replaceRegion:MTLRegionMake2D(0, 0, cw, ch)
                              mipmapLevel:0
                                withBytes:src + y_bytes + c_bytes
                              bytesPerRow:cw];
      } else {
        if (storage->planes[0] == nil) {
          return core::ErrorCode::render_failed;
        }
        [storage->planes[0] replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:0
                                withBytes:src
                              bytesPerRow:static_cast<std::size_t>(w) * 4U];
      }

      storage->texture.color = external.color;
      storage->texture.completion_fence = 0;
      storage->texture.kind = hal::TextureKind::native_texture;
      storage->texture.native_texture = (__bridge const void*)storage->planes[0];
      return hal::ImportedTexture{core::FrameRef(std::move(handle)), 0};
    }

    return core::ErrorCode::unsupported_format;
  }
}

void MetalGpuContext::clear_pools() noexcept { impl_->clear_pools(); }

void* MetalGpuContext::native_device() const noexcept {
  return (__bridge void*)impl_->device;
}

void* MetalGpuContext::native_command_queue() const noexcept {
  return (__bridge void*)impl_->command_queue;
}

void* MetalGpuContext::native_shared_event() const noexcept {
  return (__bridge void*)impl_->shared_event;
}

bool MetalGpuContext::timeline_available() const noexcept {
  return impl_ != nullptr && impl_->shared_event != nil;
}

std::uint64_t MetalGpuContext::next_timeline_value() noexcept {
  return impl_->timeline_value.fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool MetalGpuContext::wait_cpu(core::FrameSync sync) {
  if (sync.seq == 0 || !timeline_available()) {
    return true;
  }
  @autoreleasepool {
    id<MTLSharedEvent> event = impl_->shared_event;
    // 分片等待：单次超时不代表失败，同时避免设备异常时永久挂死呈现线程。
    for (int attempt = 0; attempt < 50; ++attempt) {
      if ([event waitUntilSignaledValue:sync.seq timeoutMS:100]) {
        return true;
      }
    }
  }
  return false;
}

const void* MetalGpuContext::plane_texture(const core::FrameRef& frame,
                                           std::size_t plane_index) noexcept {
  if (!frame.valid() || plane_index >= 3) {
    return nullptr;
  }
  const auto* storage = frame.as<MetalTextureStorage>();
  if (storage == nullptr || plane_index >= storage->plane_count) {
    return nullptr;
  }
  return (__bridge const void*)storage->planes[plane_index];
}

std::size_t MetalGpuContext::plane_count(const core::FrameRef& frame) noexcept {
  if (!frame.valid()) {
    return 0;
  }
  const auto* storage = frame.as<MetalTextureStorage>();
  return storage != nullptr ? storage->plane_count : 0;
}

bool MetalGpuContext::readback_to_cpu(const core::FrameRef& frame) noexcept {
  if (!frame.valid()) {
    return false;
  }
  auto* storage = const_cast<MetalTextureStorage*>(frame.as<MetalTextureStorage>());
  if (storage == nullptr || storage->planes[0] == nil || storage->cpu_pixels.empty()) {
    return false;
  }
  const std::uint32_t w = storage->texture.width;
  const std::uint32_t h = storage->texture.height;
  [storage->planes[0] getBytes:storage->cpu_pixels.data()
                   bytesPerRow:static_cast<std::size_t>(w) * 4U
                    fromRegion:MTLRegionMake2D(0, 0, w, h)
                   mipmapLevel:0];
  return true;
}

}  // namespace mediaflow::platform::apple
