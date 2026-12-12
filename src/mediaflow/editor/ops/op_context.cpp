// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/ops/ops.hpp"

#include <utility>

#include "mediaflow/editor/clip_decode_session.hpp"
#include "mediaflow/ffmpeg/soft_image_decoder.hpp"
#include "mediaflow/hal/video_decoder.hpp"

namespace mediaflow::editor {
namespace {

std::vector<std::unique_ptr<hal::IImageDecoder>> create_image_decoders(
    const core::BackendRegistry& backends) {
  std::vector<std::unique_ptr<hal::IImageDecoder>> decoders;
  for (const core::BackendInfo& info : backends.available(core::BackendKind::image_decoder)) {
    auto created = backends.create(core::BackendKind::image_decoder, info.name);
    if (created && created.value() != nullptr) {
      if (auto* raw = dynamic_cast<hal::IImageDecoder*>(created.value().get()); raw != nullptr) {
        created.value().release();
        decoders.emplace_back(raw);
      }
    }
  }
  decoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageDecoder>());
  return decoders;
}

}  // namespace

core::BufferTraits dynamic_packet_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new DynamicDecodedPacket{}; };
  traits.destroy = [](void* ptr) { delete static_cast<DynamicDecodedPacket*>(ptr); };
  traits.reset = [](void* ptr) { static_cast<DynamicDecodedPacket*>(ptr)->raw_frame.reset(); };
  return traits;
}

core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* storage = new CpuTextureStorage{};
    storage->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    storage->texture.native_texture = storage->pixels.data();
    storage->texture.width = width;
    storage->texture.height = height;
    storage->texture.format = hal::PixelFormat::bgra8;
    storage->texture.kind = hal::TextureKind::cpu_buffer;
    storage->texture.color = kWorkingColor;
    return storage;
  };
  traits.destroy = [](void* ptr) { delete static_cast<CpuTextureStorage*>(ptr); };
  return traits;
}

std::optional<hal::PixelFormat> hal_pixel_format_from_layout(
    pipeline::PixelLayout layout) noexcept {
  switch (layout) {
    case pipeline::PixelLayout::nv12:
      return hal::PixelFormat::nv12;
    case pipeline::PixelLayout::yuv420p:
      return hal::PixelFormat::yuv420p;
    case pipeline::PixelLayout::bgra8:
      return hal::PixelFormat::bgra8;
    case pipeline::PixelLayout::rgba8:
      return hal::PixelFormat::rgba8;
    case pipeline::PixelLayout::yuv422p:
    case pipeline::PixelLayout::yuv444p:
      return std::nullopt;
  }
  return std::nullopt;
}

pipeline::PixelLayout pixel_layout_from_hal(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case hal::PixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::PixelFormat::rgba8:
      return pipeline::PixelLayout::rgba8;
    case hal::PixelFormat::bgra8:
    default:
      return pipeline::PixelLayout::bgra8;
  }
}

std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept {
  return {static_cast<float>(transform.scale_x), 0.0F, 0.0F, 0.0F,
          0.0F, static_cast<float>(transform.scale_y), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(transform.translate_x),
          static_cast<float>(transform.translate_y), 0.0F, 1.0F};
}

OpContext::OpContext(EditorRuntime& rt, hal::IRenderer& rend,
                     const pipeline::ClipSessionManagerConfig& session_config)
    : runtime(rt),
      renderer(rend),
      packet_pool(dynamic_packet_traits(), 32),
      image_decoders(create_image_decoders(rt.backends)),
      probe_cache_(std::make_unique<SourceProbeCache>()) {
  session_manager_ = std::make_unique<pipeline::ClipSessionManager>(
      session_config,
      [this](core::ClipId clip_id, core::SourceId source_id)
          -> std::unique_ptr<pipeline::IClipDecodeSession> {
        const std::optional<std::string> path = source_path(source_id);
        if (!path.has_value()) {
          return nullptr;
        }
        return std::make_unique<RealClipDecodeSession>(
            *path, runtime.backends, clip_io_exec(clip_id), clip_decode_exec(clip_id),
            runtime.clock.fps_numerator(), renderer.color_convert_renderer() != nullptr,
            probe_cache_.get());
      });
}

OpContext::~OpContext() { shutdown(); }

core::SerialExecutor& OpContext::clip_decode_exec(core::ClipId clip_id) {
  std::lock_guard<std::mutex> lock(exec_mutex_);
  auto it = clip_decode_execs_.find(clip_id);
  if (it == clip_decode_execs_.end()) {
    it = clip_decode_execs_
             .emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool))
             .first;
  }
  return *it->second;
}

core::SerialExecutor& OpContext::clip_io_exec(core::ClipId clip_id) {
  std::lock_guard<std::mutex> lock(exec_mutex_);
  auto it = clip_io_execs_.find(clip_id);
  if (it == clip_io_execs_.end()) {
    it = clip_io_execs_.emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool)).first;
  }
  return *it->second;
}

core::Executor& OpContext::gpu_or_render_exec() noexcept {
  if (renderer.color_convert_renderer() != nullptr) {
    return renderer.context().executor();
  }
  return runtime.render;
}

core::FrameBufferPool& OpContext::cpu_bgra_pool(std::uint32_t width, std::uint32_t height) {
  const std::uint64_t key = (static_cast<std::uint64_t>(width) << 32U) | height;
  std::lock_guard<std::mutex> lock(cpu_pools_mutex_);
  auto it = cpu_pools_.find(key);
  if (it == cpu_pools_.end()) {
    it = cpu_pools_
             .emplace(key, std::make_unique<core::FrameBufferPool>(cpu_texture_traits(width, height),
                                                                  8))
             .first;
  }
  return *it->second;
}

core::Status OpContext::ensure_renderer_configured(std::uint32_t width, std::uint32_t height) {
  const hal::TextureKind out_kind =
      (prefer_gpu_native_output && renderer.color_convert_renderer() != nullptr)
          ? hal::TextureKind::native_texture
          : hal::TextureKind::cpu_buffer;
  if (renderer_configured_ && configured_w_ == width && configured_h_ == height &&
      configured_kind_ == out_kind) {
    return {};
  }
  hal::RendererConfig rcfg;
  rcfg.output = hal::TextureDescriptor{out_kind, hal::PixelFormat::bgra8, width, height};
  rcfg.output_color = kWorkingColor;
  const core::Status st = renderer.compositor_renderer()->configure(rcfg);
  if (st.ok()) {
    renderer_configured_ = true;
    configured_w_ = width;
    configured_h_ = height;
    configured_kind_ = out_kind;
  }
  return st;
}

std::optional<std::string> OpContext::source_path(core::SourceId source_id) {
  std::lock_guard<std::mutex> lock(sources_mutex);
  const auto it = sources.find(source_id);
  if (it == sources.end()) {
    return std::nullopt;
  }
  return it->second.path;
}

void OpContext::shutdown() noexcept {
  if (session_manager_ != nullptr) {
    session_manager_->clear_idle();
  }
  {
    std::lock_guard<std::mutex> lock(image_cache_mutex);
    image_cache.clear();
  }
  {
    std::lock_guard<std::mutex> lock(cpu_pools_mutex_);
    cpu_pools_.clear();
  }
  if (probe_cache_ != nullptr) {
    probe_cache_->clear();
  }
}

}  // namespace mediaflow::editor
