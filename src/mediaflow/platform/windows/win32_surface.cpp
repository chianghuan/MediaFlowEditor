#include "mediaflow/platform/windows/win32_surface.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace mediaflow::platform::windows {
namespace {

constexpr std::uint8_t kOpaque = 255;

}  // namespace

DesktopVideoSurface::DesktopVideoSurface(DesktopSurfaceConfig config)
    : window_(DesktopWindowConfig{config.width, config.height, std::move(config.title)}),
      presenter_(window_) {}

DesktopVideoSurface::~DesktopVideoSurface() = default;

core::Status DesktopVideoSurface::create() { return window_.create(); }

int DesktopVideoSurface::run_message_loop() { return window_.run_message_loop(); }

void DesktopVideoSurface::close() noexcept { window_.close(); }

void DesktopVideoSurface::set_key_callback(DesktopWindow::KeyCallback callback) {
  window_.set_key_callback(std::move(callback));
}

void DesktopVideoSurface::set_overlay_provider(DesktopWindow::OverlayProvider provider) {
  window_.set_overlay_provider(std::move(provider));
}

bool DesktopVideoSurface::is_open() const noexcept { return window_.is_open(); }

editor::SurfaceInfo DesktopVideoSurface::info() const {
  const auto [width, height] = window_.client_size();
  return editor::SurfaceInfo{width, height};
}

hal::IRenderer& DesktopVideoSurface::renderer() noexcept { return renderer_; }

void DesktopVideoSurface::on_flow_destroy() noexcept { renderer_.release_resources(); }

core::Status DesktopVideoSurface::present(const core::VideoToken& /*token*/,
                                          const core::FrameRef& frame) {
  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr || texture->width == 0 ||
      texture->height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (texture->kind != hal::TextureKind::cpu_buffer ||
      (texture->format != hal::PixelFormat::bgra8 &&
       texture->format != hal::PixelFormat::rgba8)) {
    return core::ErrorCode::unsupported_format;
  }
  if (!window_.is_open()) {
    return core::ErrorCode::shutting_down;
  }

  const auto [viewport_width, viewport_height] = window_.client_size();
  const editor::PresentRect rect = editor::fit_into(
      texture->width, texture->height, viewport_width, viewport_height);
  if (rect.width == 0 || rect.height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  last_rect_ = rect;

  // 视口缓冲：先铺不透明黑边，再把画布按最近邻缩放填入落点。
  scaled_.assign(static_cast<std::size_t>(viewport_width) * viewport_height * 4, 0);
  for (std::size_t index = 3; index < scaled_.size(); index += 4) {
    scaled_[index] = kOpaque;
  }

  const auto* source = static_cast<const std::uint8_t*>(texture->native_texture);
  const bool swap_red_blue = texture->format == hal::PixelFormat::rgba8;
  const std::uint64_t canvas_width = texture->width;
  const std::uint64_t canvas_height = texture->height;
  for (std::uint32_t row = 0; row < rect.height; ++row) {
    const std::uint32_t source_y =
        std::min<std::uint32_t>(static_cast<std::uint32_t>(row * canvas_height / rect.height),
                                texture->height - 1);
    const std::size_t source_row =
        static_cast<std::size_t>(source_y) * texture->width * 4;
    std::uint8_t* destination =
        scaled_.data() + (static_cast<std::size_t>(rect.y + row) * viewport_width + rect.x) * 4;
    for (std::uint32_t column = 0; column < rect.width; ++column) {
      const std::uint32_t source_x =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(column * canvas_width / rect.width),
                                  texture->width - 1);
      const std::uint8_t* pixel = source + source_row + static_cast<std::size_t>(source_x) * 4;
      destination[0] = swap_red_blue ? pixel[2] : pixel[0];
      destination[1] = pixel[1];
      destination[2] = swap_red_blue ? pixel[0] : pixel[2];
      destination[3] = pixel[3];
      destination += 4;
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
