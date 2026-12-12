// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/win32_surface.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace mediaflow::platform::windows {
namespace {

constexpr std::uint32_t kOpaqueBlackBgra = 0xFF000000U;

inline std::uint32_t swap_rb_u32(std::uint32_t px) noexcept {
  return (px & 0xFF00FF00U) | ((px & 0x000000FFU) << 16) | ((px & 0x00FF0000U) >> 16);
}

#if defined(MEDIAFLOW_HAS_VULKAN)
vulkan::VulkanContextOptions make_win32_vulkan_options() {
  vulkan::VulkanContextOptions opts;
  opts.required_instance_extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
  opts.optional_instance_extensions = {"VK_EXT_swapchain_colorspace"};
  opts.enable_swapchain = true;
  return opts;
}
#endif

}  // namespace

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    :
#if defined(MEDIAFLOW_HAS_VULKAN)
      vulkan_renderer_(config.prefer_vulkan
                           ? std::make_unique<vulkan::VulkanRenderer>(make_win32_vulkan_options())
                           : nullptr),
#endif
      window_(DesktopWindowConfig{config.width, config.height, std::move(config.title)}),
      presenter_(window_) {
#if defined(MEDIAFLOW_HAS_VULKAN)
  use_vulkan_ = vulkan_renderer_ != nullptr && vulkan_renderer_->valid() &&
                vulkan_renderer_->vulkan_context().swapchain_supported();
#endif
}

DesktopVideoSurface::~DesktopVideoSurface() {
#if defined(MEDIAFLOW_HAS_VULKAN)
  window_.detach_vulkan();
#endif
}

core::Status DesktopVideoSurface::create() {
  const core::Status created = window_.create();
  if (!created.ok()) {
    return created;
  }
#if defined(MEDIAFLOW_HAS_VULKAN)
  if (use_vulkan_ && vulkan_renderer_ != nullptr) {
    if (!window_.attach_vulkan(vulkan_renderer_->vulkan_context()).ok()) {
      // SwapChain 挂载失败时平滑降级回 CPU + GDI 渲染。
      use_vulkan_ = false;
    }
  }
#endif
  return {};
}

int DesktopVideoSurface::run_message_loop() { return window_.run_message_loop(); }

void DesktopVideoSurface::close() noexcept { window_.close(); }

void DesktopVideoSurface::set_key_callback(DesktopWindow::KeyCallback callback) {
  window_.set_key_callback(std::move(callback));
}

void DesktopVideoSurface::set_overlay_provider(DesktopWindow::OverlayProvider provider) {
  window_.set_overlay_provider(std::move(provider));
}

void DesktopVideoSurface::set_progress_provider(DesktopWindow::ProgressProvider provider) {
  window_.set_progress_provider(std::move(provider));
}

void DesktopVideoSurface::set_scrub_callback(DesktopWindow::ScrubCallback callback) {
  window_.set_scrub_callback(std::move(callback));
}

bool DesktopVideoSurface::is_open() const noexcept { return window_.is_open(); }

editor::SurfaceInfo DesktopVideoSurface::info() const {
  const auto [width, height] = window_.client_size();
  return editor::SurfaceInfo{width, height};
}

hal::IRenderer& DesktopVideoSurface::renderer() noexcept {
#if defined(MEDIAFLOW_HAS_VULKAN)
  if (use_vulkan_ && vulkan_renderer_ != nullptr) {
    return *vulkan_renderer_;
  }
#endif
  return cpu_renderer_;
}

void DesktopVideoSurface::on_pipeline_destroy() noexcept {
#if defined(MEDIAFLOW_HAS_VULKAN)
  window_.release_vulkan_cached_frame();
  if (vulkan_renderer_ != nullptr) {
    vulkan_renderer_->reset_pools();
  }
#endif
  cpu_renderer_.release_resources();
}

core::Status DesktopVideoSurface::present(const core::VideoToken& /*token*/,
                                          const core::FrameRef& frame) {
  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0 ||
      texture->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (!window_.is_open()) {
    return core::ErrorCode::shutting_down;
  }

  // 上游合成是异步提交：呈现前必须等到该帧的 GPU 工作完成，否则会读到未写完的画面。
  // CPU 渲染路径的帧序号恒为 0，wait_cpu 默认实现直接返回。
  const core::FrameSync sync = frame.sync();
  if (!sync.ready()) {
    renderer().context().wait_cpu(sync);
  }

  const auto [viewport_width, viewport_height] = window_.client_size();
  const editor::PresentRect rect =
      editor::fit_into(texture->width, texture->height, viewport_width, viewport_height);
  if (rect.width == 0 || rect.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  last_rect_ = rect;

#if defined(MEDIAFLOW_HAS_VULKAN)
  // Vulkan 零回读上屏快路径：直接将合成输出 VkImage 经 SwapChain + 显示器色域矩阵上屏。
  if (texture->kind == hal::TextureKind::native_texture && use_vulkan_) {
    const core::Status submitted =
        window_.present_vulkan_frame(frame, rect.x, rect.y, rect.width, rect.height);
    if (submitted.ok()) {
      ++presented_;
    }
    return submitted;
  }
#endif

  if (texture->kind != hal::TextureKind::cpu_buffer ||
      (texture->format != hal::PixelFormat::bgra8 &&
       texture->format != hal::PixelFormat::rgba8)) {
    return core::ErrorCode::unsupported_format;
  }

  const auto* source = static_cast<const std::uint8_t*>(texture->native_texture);
  const bool swap_red_blue = texture->format == hal::PixelFormat::rgba8;

  // 1:1 满视口 BGRA 直通：跳过整帧清黑与最近邻缩放拷贝。
  if (!swap_red_blue && rect.x == 0 && rect.y == 0 && rect.width == viewport_width &&
      rect.height == viewport_height && texture->width == viewport_width &&
      texture->height == viewport_height) {
    const core::Status submitted =
        presenter_.present_bgra(source, viewport_width, viewport_height);
    if (submitted.ok()) {
      ++presented_;
    }
    return submitted;
  }

  const std::size_t viewport_bytes = static_cast<std::size_t>(viewport_width) * viewport_height * 4;
  if (scaled_.size() != viewport_bytes) {
    scaled_.resize(viewport_bytes);
  }
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(scaled_.data());
  if (rect.y > 0) {
    std::fill_n(dst_u32, static_cast<std::size_t>(rect.y) * viewport_width, kOpaqueBlackBgra);
  }
  const std::uint32_t bottom_y = rect.y + rect.height;
  if (bottom_y < viewport_height) {
    std::fill_n(dst_u32 + static_cast<std::size_t>(bottom_y) * viewport_width,
                static_cast<std::size_t>(viewport_height - bottom_y) * viewport_width,
                kOpaqueBlackBgra);
  }

  std::vector<std::uint32_t> src_x_table(rect.width);
  const std::uint64_t canvas_width = texture->width;
  const std::uint64_t canvas_height = texture->height;
  for (std::uint32_t column = 0; column < rect.width; ++column) {
    src_x_table[column] = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(column * canvas_width / rect.width), texture->width - 1);
  }

  const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(source);
  const std::uint32_t right_x = rect.x + rect.width;
  for (std::uint32_t row = 0; row < rect.height; ++row) {
    std::uint32_t* row_dst =
        dst_u32 + static_cast<std::size_t>(rect.y + row) * viewport_width;
    if (rect.x > 0) {
      std::fill_n(row_dst, rect.x, kOpaqueBlackBgra);
    }
    if (right_x < viewport_width) {
      std::fill_n(row_dst + right_x, viewport_width - right_x, kOpaqueBlackBgra);
    }
    const std::uint32_t source_y =
        std::min<std::uint32_t>(static_cast<std::uint32_t>(row * canvas_height / rect.height),
                                texture->height - 1);
    const std::uint32_t* row_src = src_u32 + static_cast<std::size_t>(source_y) * texture->width;
    std::uint32_t* out = row_dst + rect.x;
    if (!swap_red_blue) {
      for (std::uint32_t column = 0; column < rect.width; ++column) {
        out[column] = row_src[src_x_table[column]];
      }
    } else {
      for (std::uint32_t column = 0; column < rect.width; ++column) {
        out[column] = swap_rb_u32(row_src[src_x_table[column]]);
      }
    }
  }

  const core::Status submitted =
      presenter_.present_bgra(scaled_.data(), viewport_width, viewport_height);
  if (submitted.ok()) {
    ++presented_;
  }
  return submitted;
}

}  // namespace mediaflow::platform::windows
