// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/win32_window.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <type_traits>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#if defined(MEDIAFLOW_HAS_VULKAN)
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "mediaflow/platform/vulkan/vulkan_gpu_context.hpp"
#include "mediaflow/platform/vulkan/vulkan_swapchain.hpp"
#include "mediaflow/platform/windows/win32_display_color.hpp"
#endif

#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::windows {
namespace {

constexpr wchar_t kWindowClassName[] = L"MediaFlowDesktopPreview";
constexpr UINT kPresentMessage = WM_APP + 1;
constexpr UINT_PTR kOverlayTimer = 1;
constexpr UINT kOverlayIntervalMs = 16;
// 左上角叠层区域：读秒器刷新只重绘这一块，避免整帧重传。
constexpr RECT kOverlayRegion{8, 6, 360, 44};
// 底部进度条几何参数（仅在宿主注册 progress_provider 后绘制）。
constexpr LONG kScrubBarHeight = 44;
constexpr LONG kScrubPadX = 16;
constexpr LONG kScrubTrackTop = 26;
constexpr LONG kScrubTrackHeight = 6;
constexpr LONG kScrubThumbRadius = 7;
constexpr LONG kScrubThumbActiveRadius = 9;

RECT scrub_bar_rect(const RECT& client) noexcept {
  const LONG top = std::max<LONG>(0, client.bottom - kScrubBarHeight);
  return RECT{0, top, client.right, client.bottom};
}

double x_to_fraction(int x, LONG client_width) noexcept {
  const LONG left = kScrubPadX;
  const LONG right = std::max<LONG>(left + 1, client_width - kScrubPadX);
  const double raw = static_cast<double>(x - left) / static_cast<double>(right - left);
  return std::clamp(raw, 0.0, 1.0);
}

#if defined(MEDIAFLOW_HAS_VULKAN)
template <typename HandleT>
std::uint64_t vk_handle_to_u64(HandleT handle) noexcept {
  if constexpr (std::is_pointer_v<HandleT>) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
  } else {
    return static_cast<std::uint64_t>(handle);
  }
}

vulkan::DisplayColorTransform to_vulkan_display_color(const DisplayColorMatrix3x3& m) noexcept {
  vulkan::DisplayColorTransform out;
  out.enabled = m.enabled;
  out.row0 = m.row0;
  out.row1 = m.row1;
  out.row2 = m.row2;
  return out;
}
#endif

}  // namespace

struct DesktopWindow::Impl {
  explicit Impl(DesktopWindowConfig window_config) : config(std::move(window_config)) {}

  ~Impl() {
#if defined(MEDIAFLOW_HAS_VULKAN)
    detach_vulkan();
    destroy_overlay_dib();
#endif
    if (font != nullptr) {
      DeleteObject(font);
    }
    if (bar_font != nullptr) {
      DeleteObject(bar_font);
    }
  }

#if defined(MEDIAFLOW_HAS_VULKAN)
  void destroy_overlay_dib() noexcept {
    if (overlay_dc != nullptr) {
      if (overlay_old_bmp != nullptr) {
        SelectObject(overlay_dc, overlay_old_bmp);
        overlay_old_bmp = nullptr;
      }
      DeleteDC(overlay_dc);
      overlay_dc = nullptr;
    }
    if (overlay_bmp != nullptr) {
      DeleteObject(overlay_bmp);
      overlay_bmp = nullptr;
    }
    overlay_dib_bits = nullptr;
    overlay_dib_w = 0;
    overlay_dib_h = 0;
  }

  bool ensure_overlay_dib(std::uint32_t w, std::uint32_t h) noexcept {
    if (w == 0 || h == 0) {
      return false;
    }
    if (overlay_dc != nullptr && overlay_bmp != nullptr && overlay_dib_bits != nullptr &&
        overlay_dib_w == w && overlay_dib_h == h) {
      return true;
    }
    destroy_overlay_dib();
    HDC screen_dc = GetDC(nullptr);
    overlay_dc = CreateCompatibleDC(screen_dc);
    if (screen_dc != nullptr) {
      ReleaseDC(nullptr, screen_dc);
    }
    if (overlay_dc == nullptr) {
      return false;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = static_cast<LONG>(w);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(h);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    overlay_bmp = CreateDIBSection(overlay_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (overlay_bmp == nullptr || bits == nullptr) {
      destroy_overlay_dib();
      return false;
    }
    overlay_old_bmp = SelectObject(overlay_dc, overlay_bmp);
    overlay_dib_bits = static_cast<std::uint8_t*>(bits);
    overlay_dib_w = w;
    overlay_dib_h = h;
    return true;
  }

  // 仅在 Win32 UI 线程调用：将左上角文本（灰度抗锯齿转透明 Alpha + 投影）与底部不透明进度条
  // 渲染至 overlay_pixels 缓冲，供 Vulkan Present Pass 零闪烁混合。
  bool refresh_vulkan_overlay_ui_thread(HWND target_hwnd) {
    RECT client{};
    if (!GetClientRect(target_hwnd, &client) || client.right <= 0 || client.bottom <= 0) {
      return false;
    }
    const auto w = static_cast<std::uint32_t>(client.right);
    const auto h = static_cast<std::uint32_t>(client.bottom);

    OverlayProvider ov_provider;
    ProgressProvider prog_provider;
    bool is_dragging = false;
    bool is_hovering = false;
    double current_drag_frac = 0.0;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ov_provider = overlay;
      prog_provider = progress_provider;
      is_dragging = dragging;
      is_hovering = hovering_bar;
      current_drag_frac = drag_fraction;
    }

    if (!ov_provider && !prog_provider) {
      std::lock_guard<std::mutex> olock(overlay_mutex);
      const bool had = !overlay_pixels.empty();
      overlay_pixels.clear();
      overlay_w = 0;
      overlay_h = 0;
      if (had) {
        ++overlay_generation;
      }
      return had;
    }

    const std::wstring text = ov_provider ? ov_provider() : std::wstring{};
    ProgressOverlay prog{};
    double frac = 0.0;
    if (prog_provider) {
      prog = prog_provider();
      frac = std::clamp(is_dragging ? current_drag_frac : prog.fraction, 0.0, 1.0);
    }

    // 跳过内容完全未变化时的重复光栅化与上传。
    if (w == last_ov_w && h == last_ov_h && text == last_ov_text && prog.label == last_ov_label &&
        std::abs(frac - last_ov_frac) < 1e-4 && is_dragging == last_ov_dragging &&
        is_hovering == last_ov_hovering && static_cast<bool>(prog_provider) == last_ov_has_prog) {
      return false;
    }

    if (!ensure_overlay_dib(w, h)) {
      return false;
    }

    const std::size_t total_bytes = static_cast<std::size_t>(w) * h * 4U;
    std::memset(overlay_dib_bits, 0, total_bytes);

    // 1) 左上角读秒文字：用灰度抗锯齿画白字于黑底，再将亮度转成直通 Alpha 并生成 1px 黑色投影。
    if (!text.empty()) {
      const std::uint32_t box_w = std::min<std::uint32_t>(w, 420U);
      const std::uint32_t box_h = std::min<std::uint32_t>(h, 48U);
      if (font == nullptr) {
        font = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           FIXED_PITCH | FF_MODERN, L"Consolas");
      }
      const HGDIOBJ prev_font = SelectObject(
          overlay_dc,
          font != nullptr ? static_cast<HGDIOBJ>(font) : GetStockObject(DEFAULT_GUI_FONT));
      SetBkMode(overlay_dc, TRANSPARENT);
      SetTextColor(overlay_dc, RGB(255, 255, 255));
      TextOutW(overlay_dc, 10, 10, text.c_str(), static_cast<int>(text.size()));
      SelectObject(overlay_dc, prev_font);
      GdiFlush();

      std::vector<std::uint8_t> mask(static_cast<std::size_t>(box_w) * box_h, 0);
      for (std::uint32_t y = 0; y < box_h; ++y) {
        const std::uint8_t* row = overlay_dib_bits + static_cast<std::size_t>(y) * w * 4U;
        for (std::uint32_t x = 0; x < box_w; ++x) {
          const std::uint8_t lum =
              std::max({row[x * 4U + 0], row[x * 4U + 1], row[x * 4U + 2]});
          mask[static_cast<std::size_t>(y) * box_w + x] = lum;
        }
      }
      // 回填带 1px 黑色投影的直通 Alpha BGRA。
      for (std::uint32_t y = 0; y < box_h; ++y) {
        std::uint8_t* row = overlay_dib_bits + static_cast<std::size_t>(y) * w * 4U;
        for (std::uint32_t x = 0; x < box_w; ++x) {
          const std::uint8_t fg = mask[static_cast<std::size_t>(y) * box_w + x];
          const std::uint8_t sh =
              (x > 0 && y > 0) ? mask[static_cast<std::size_t>(y - 1) * box_w + (x - 1)] : 0;
          if (fg == 0 && sh == 0) {
            row[x * 4U + 0] = 0;
            row[x * 4U + 1] = 0;
            row[x * 4U + 2] = 0;
            row[x * 4U + 3] = 0;
          } else {
            // 合成白色前景 over 黑色阴影（直通 Alpha）。
            const float a_fg = static_cast<float>(fg) / 255.0F;
            const float a_sh = static_cast<float>(sh) / 255.0F;
            const float a_out = a_fg + a_sh * (1.0F - a_fg);
            const float c = a_out > 1e-4F ? (a_fg / a_out) : 0.0F;
            const auto v = static_cast<std::uint8_t>(std::clamp(c * 255.0F + 0.5F, 0.0F, 255.0F));
            row[x * 4U + 0] = v;
            row[x * 4U + 1] = v;
            row[x * 4U + 2] = v;
            row[x * 4U + 3] =
                static_cast<std::uint8_t>(std::clamp(a_out * 255.0F + 0.5F, 0.0F, 255.0F));
          }
        }
      }
    }

    // 2) 底部进度条：复用现有 GDI 绘制，再把底栏区域 Alpha 统一置为 0xFF（100% 不透明）。
    if (prog_provider) {
      draw_scrubber(overlay_dc, client);
      GdiFlush();
      const LONG bar_h = std::min<LONG>(kScrubBarHeight, client.bottom);
      const auto start_y = static_cast<std::uint32_t>(std::max<LONG>(0, client.bottom - bar_h));
      for (std::uint32_t y = start_y; y < h; ++y) {
        auto* row_u32 =
            reinterpret_cast<std::uint32_t*>(overlay_dib_bits + static_cast<std::size_t>(y) * w * 4U);
        for (std::uint32_t x = 0; x < w; ++x) {
          row_u32[x] |= 0xFF000000U;
        }
      }
    }

    {
      std::lock_guard<std::mutex> olock(overlay_mutex);
      overlay_pixels.resize(total_bytes);
      std::memcpy(overlay_pixels.data(), overlay_dib_bits, total_bytes);
      overlay_w = w;
      overlay_h = h;
      ++overlay_generation;
    }

    last_ov_w = w;
    last_ov_h = h;
    last_ov_text = text;
    last_ov_label = prog.label;
    last_ov_frac = frac;
    last_ov_dragging = is_dragging;
    last_ov_hovering = is_hovering;
    last_ov_has_prog = static_cast<bool>(prog_provider);
    return true;
  }

  void refresh_display_color_locked(HWND target_hwnd) noexcept {
    if (target_hwnd == nullptr) {
      return;
    }
    HMONITOR mon = MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTONEAREST);
    if (mon != nullptr && mon == last_monitor && display_color_initialized) {
      return;
    }
    last_monitor = mon;
    display_color_initialized = true;
    cached_display_color = to_vulkan_display_color(query_window_display_color(target_hwnd));
  }

  void force_refresh_display_color(HWND target_hwnd) noexcept {
    std::lock_guard<std::mutex> vlock(vulkan_mutex);
    last_monitor = nullptr;
    display_color_initialized = false;
    refresh_display_color_locked(target_hwnd);
  }

  void represent_vulkan_overlay(HWND target_hwnd) {
    RECT client{};
    if (!GetClientRect(target_hwnd, &client) || client.right <= 0 || client.bottom <= 0) {
      return;
    }
    const auto w = static_cast<std::uint32_t>(client.right);
    const auto h = static_cast<std::uint32_t>(client.bottom);

    std::lock_guard<std::mutex> vlock(vulkan_mutex);
    if (!vulkan_swapchain) {
      return;
    }
    refresh_display_color_locked(target_hwnd);

    std::lock_guard<std::mutex> olock(overlay_mutex);
    vulkan::OverlayBitmap ov{};
    const vulkan::OverlayBitmap* ov_ptr = nullptr;
    if (!overlay_pixels.empty() && overlay_w > 0 && overlay_h > 0) {
      ov.bgra = overlay_pixels.data();
      ov.width = overlay_w;
      ov.height = overlay_h;
      ov.generation = overlay_generation;
      ov_ptr = &ov;
    }
    static_cast<void>(
        vulkan_swapchain->represent_overlay(w, h, cached_display_color, ov_ptr));
  }

  void detach_vulkan() noexcept {
    std::lock_guard<std::mutex> vlock(vulkan_mutex);
    if (vulkan_swapchain) {
      vulkan_swapchain->destroy();
      vulkan_swapchain.reset();
    }
    if (vk_surface != VK_NULL_HANDLE && vk_instance != VK_NULL_HANDLE) {
      auto destroy_surface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
          vkGetInstanceProcAddr(vk_instance, "vkDestroySurfaceKHR"));
      if (destroy_surface != nullptr) {
        destroy_surface(vk_instance, vk_surface, nullptr);
      }
      vk_surface = VK_NULL_HANDLE;
    }
    vk_instance = VK_NULL_HANDLE;
    vulkan_attached = false;
  }
#endif

  // 叠层文本在锁外取值：宿主回调可能跨线程读取播放器状态。
  void draw_overlay(HDC device) {
    OverlayProvider provider;
    {
      std::lock_guard<std::mutex> lock(mutex);
      provider = overlay;
    }
    if (!provider) {
      return;
    }
    const std::wstring text = provider();
    if (text.empty()) {
      return;
    }
    if (font == nullptr) {
      font = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         FIXED_PITCH | FF_MODERN, L"Consolas");
    }
    const HGDIOBJ previous = SelectObject(
        device, font != nullptr ? static_cast<HGDIOBJ>(font) : GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(device, TRANSPARENT);
    const int length = static_cast<int>(text.size());
    // 先画深色投影再画白色文字，保证亮画面上也能读清。
    SetTextColor(device, RGB(0, 0, 0));
    TextOutW(device, 11, 11, text.c_str(), length);
    SetTextColor(device, RGB(255, 255, 255));
    TextOutW(device, 10, 10, text.c_str(), length);
    SelectObject(device, previous);
  }

  void draw_scrubber(HDC device, const RECT& client) {
    ProgressProvider provider;
    bool is_dragging = false;
    bool is_hovering = false;
    double current_drag_frac = 0.0;
    {
      std::lock_guard<std::mutex> lock(mutex);
      provider = progress_provider;
      is_dragging = dragging;
      is_hovering = hovering_bar;
      current_drag_frac = drag_fraction;
    }
    if (!provider) {
      return;
    }
    const LONG bar_w = client.right;
    const LONG bar_h = std::min<LONG>(kScrubBarHeight, client.bottom);
    if (bar_w <= kScrubPadX * 2 + 20 || bar_h < 28) {
      return;
    }
    const ProgressOverlay info = provider();
    const double frac =
        std::clamp(is_dragging ? current_drag_frac : info.fraction, 0.0, 1.0);

    // 用内存 DC 离屏绘制 44px 底栏后一次 BitBlt 上屏，避免拖拽与 60Hz 刷新闪烁。
    HDC mem_dc = CreateCompatibleDC(device);
    if (mem_dc == nullptr) {
      return;
    }
    HBITMAP mem_bmp = CreateCompatibleBitmap(device, bar_w, bar_h);
    if (mem_bmp == nullptr) {
      DeleteDC(mem_dc);
      return;
    }
    const HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);

    // 1) 深色底栏背景 + 顶部 1px 分隔线
    const RECT bg_rect{0, 0, bar_w, bar_h};
    HBRUSH bg_brush = CreateSolidBrush(RGB(20, 22, 27));
    FillRect(mem_dc, &bg_rect, bg_brush);
    DeleteObject(bg_brush);

    const RECT div_rect{0, 0, bar_w, 1};
    HBRUSH div_brush = CreateSolidBrush(RGB(56, 62, 74));
    FillRect(mem_dc, &div_rect, div_brush);
    DeleteObject(div_brush);

    // 2) 顶行文字：左侧提示（拖拽时高亮 SCRUB），右侧时间与耗时
    if (bar_font == nullptr) {
      bar_font = CreateFontW(-14, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             FIXED_PITCH | FF_MODERN, L"Consolas");
    }
    const HGDIOBJ old_font = SelectObject(
        mem_dc, bar_font != nullptr ? static_cast<HGDIOBJ>(bar_font)
                                    : GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(mem_dc, TRANSPARENT);
    const std::wstring left_hint = is_dragging ? L"SCRUB" : L"TIMELINE";
    SetTextColor(mem_dc, is_dragging ? RGB(255, 190, 60) : RGB(145, 155, 170));
    TextOutW(mem_dc, kScrubPadX, 5, left_hint.c_str(), static_cast<int>(left_hint.size()));

    if (!info.label.empty()) {
      SIZE text_size{};
      GetTextExtentPoint32W(mem_dc, info.label.c_str(), static_cast<int>(info.label.size()),
                            &text_size);
      const LONG label_x = std::max<LONG>(kScrubPadX + 80, bar_w - kScrubPadX - text_size.cx);
      SetTextColor(mem_dc, RGB(224, 228, 236));
      TextOutW(mem_dc, label_x, 5, info.label.c_str(), static_cast<int>(info.label.size()));
    }
    SelectObject(mem_dc, old_font);

    // 3) 轨道底槽 + 已播放进度条 + 圆形拖拽滑块
    const LONG track_left = kScrubPadX;
    const LONG track_right = bar_w - kScrubPadX;
    const LONG track_top = std::min<LONG>(kScrubTrackTop, bar_h - kScrubTrackHeight - 6);
    const LONG track_bottom = track_top + kScrubTrackHeight;
    const LONG thumb_x =
        track_left + static_cast<LONG>(static_cast<double>(track_right - track_left) * frac + 0.5);
    const LONG thumb_cy = (track_top + track_bottom) / 2;

    const RECT groove_rect{track_left, track_top, track_right, track_bottom};
    HBRUSH groove_brush = CreateSolidBrush(RGB(70, 76, 90));
    FillRect(mem_dc, &groove_rect, groove_brush);
    DeleteObject(groove_brush);

    const COLORREF accent = is_dragging ? RGB(255, 176, 36) : RGB(0, 174, 255);
    if (thumb_x > track_left) {
      const RECT filled_rect{track_left, track_top, thumb_x, track_bottom};
      HBRUSH fill_brush = CreateSolidBrush(accent);
      FillRect(mem_dc, &filled_rect, fill_brush);
      DeleteObject(fill_brush);
    }

    const LONG radius = (is_dragging || is_hovering) ? kScrubThumbActiveRadius : kScrubThumbRadius;
    HPEN thumb_pen = CreatePen(PS_SOLID, 2, accent);
    HBRUSH thumb_brush = CreateSolidBrush(RGB(255, 255, 255));
    const HGDIOBJ old_pen = SelectObject(mem_dc, thumb_pen);
    const HGDIOBJ old_brush = SelectObject(mem_dc, thumb_brush);
    Ellipse(mem_dc, thumb_x - radius, thumb_cy - radius, thumb_x + radius, thumb_cy + radius);
    SelectObject(mem_dc, old_brush);
    SelectObject(mem_dc, old_pen);
    DeleteObject(thumb_brush);
    DeleteObject(thumb_pen);

    const LONG bar_top = client.bottom - bar_h;
    BitBlt(device, 0, bar_top, bar_w, bar_h, mem_dc, 0, 0, SRCCOPY);
    SelectObject(mem_dc, old_bmp);
    DeleteObject(mem_bmp);
    DeleteDC(mem_dc);
  }

  static ATOM register_class() {
    static const ATOM atom = [] {
      WNDCLASSEXW description{};
      description.cbSize = sizeof(description);
      description.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
      description.lpfnWndProc = &Impl::proc;
      description.hInstance = GetModuleHandleW(nullptr);
      description.hCursor = LoadCursorW(nullptr, IDC_ARROW);
      description.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
      description.lpszClassName = kWindowClassName;
      return RegisterClassExW(&description);
    }();
    return atom;
  }

  static LRESULT CALLBACK proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
      const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      self = static_cast<Impl*>(create->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self == nullptr) {
      return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    switch (message) {
      case WM_CLOSE: {
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          self->open = false;
        }
        DestroyWindow(hwnd);
        return 0;
      }
      case WM_DESTROY: {
#if defined(MEDIAFLOW_HAS_VULKAN)
        self->detach_vulkan();
        self->destroy_overlay_dib();
#endif
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          self->open = false;
          self->hwnd = nullptr;
        }
        KillTimer(hwnd, kOverlayTimer);
        PostQuitMessage(0);
        return 0;
      }
      case WM_DISPLAYCHANGE: {
#if defined(MEDIAFLOW_HAS_VULKAN)
        if (self->vulkan_attached) {
          self->force_refresh_display_color(hwnd);
          self->represent_vulkan_overlay(hwnd);
        }
#endif
        return 0;
      }
      case WM_WINDOWPOSCHANGED: {
#if defined(MEDIAFLOW_HAS_VULKAN)
        if (self->vulkan_attached) {
          std::lock_guard<std::mutex> vlock(self->vulkan_mutex);
          self->refresh_display_color_locked(hwnd);
        }
#endif
        break;
      }
      case WM_SIZE: {
#if defined(MEDIAFLOW_HAS_VULKAN)
        if (self->vulkan_attached) {
          self->refresh_vulkan_overlay_ui_thread(hwnd);
          self->represent_vulkan_overlay(hwnd);
          return 0;
        }
#endif
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      case kPresentMessage: {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      case WM_TIMER: {
        if (wparam == kOverlayTimer) {
#if defined(MEDIAFLOW_HAS_VULKAN)
          if (self->vulkan_attached) {
            if (self->refresh_vulkan_overlay_ui_thread(hwnd)) {
              self->represent_vulkan_overlay(hwnd);
            }
            return 0;
          }
#endif
          RECT region = kOverlayRegion;
          InvalidateRect(hwnd, &region, FALSE);
          bool has_bar = false;
          {
            std::lock_guard<std::mutex> lock(self->mutex);
            has_bar = static_cast<bool>(self->progress_provider);
          }
          if (has_bar) {
            RECT client{};
            GetClientRect(hwnd, &client);
            RECT bar = scrub_bar_rect(client);
            InvalidateRect(hwnd, &bar, FALSE);
          }
        }
        return 0;
      }
      case WM_SETCURSOR: {
        if (LOWORD(lparam) == HTCLIENT) {
          bool hand = false;
          {
            std::lock_guard<std::mutex> lock(self->mutex);
            hand = static_cast<bool>(self->on_scrub) && (self->hovering_bar || self->dragging);
          }
          if (hand) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
          }
        }
        break;
      }
      case WM_LBUTTONDOWN: {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        ScrubCallback callback;
        double frac = 0.0;
        if (y >= client.bottom - kScrubBarHeight && y <= client.bottom) {
          frac = x_to_fraction(x, client.right);
          {
            std::lock_guard<std::mutex> lock(self->mutex);
            if (self->on_scrub) {
              self->dragging = true;
              self->hovering_bar = true;
              self->drag_fraction = frac;
              callback = self->on_scrub;
            }
          }
          if (callback) {
            SetCapture(hwnd);
#if defined(MEDIAFLOW_HAS_VULKAN)
            if (self->vulkan_attached) {
              self->refresh_vulkan_overlay_ui_thread(hwnd);
              self->represent_vulkan_overlay(hwnd);
            } else
#endif
            {
              RECT bar = scrub_bar_rect(client);
              InvalidateRect(hwnd, &bar, FALSE);
            }
            callback(ScrubPhase::begin, frac);
            return 0;
          }
        }
        break;
      }
      case WM_MOUSEMOVE: {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        const bool in_bar = (y >= client.bottom - kScrubBarHeight && y <= client.bottom);
        ScrubCallback callback;
        double frac = 0.0;
        bool need_redraw = false;
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          if (self->dragging) {
            frac = x_to_fraction(x, client.right);
            self->drag_fraction = frac;
            self->hovering_bar = true;
            callback = self->on_scrub;
            need_redraw = true;
          } else if (self->hovering_bar != in_bar) {
            self->hovering_bar = in_bar;
            need_redraw = static_cast<bool>(self->progress_provider);
          }
        }
        if (need_redraw) {
#if defined(MEDIAFLOW_HAS_VULKAN)
          if (self->vulkan_attached) {
            self->refresh_vulkan_overlay_ui_thread(hwnd);
            self->represent_vulkan_overlay(hwnd);
          } else
#endif
          {
            RECT bar = scrub_bar_rect(client);
            InvalidateRect(hwnd, &bar, FALSE);
          }
        }
        if (callback) {
          callback(ScrubPhase::move, frac);
        }
        return 0;
      }
      case WM_LBUTTONUP: {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int x = GET_X_LPARAM(lparam);
        ScrubCallback callback;
        double frac = 0.0;
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          if (self->dragging) {
            frac = x_to_fraction(x, client.right);
            self->dragging = false;
            self->drag_fraction = frac;
            callback = self->on_scrub;
          }
        }
        if (callback) {
          ReleaseCapture();
#if defined(MEDIAFLOW_HAS_VULKAN)
          if (self->vulkan_attached) {
            self->refresh_vulkan_overlay_ui_thread(hwnd);
            self->represent_vulkan_overlay(hwnd);
          } else
#endif
          {
            RECT bar = scrub_bar_rect(client);
            InvalidateRect(hwnd, &bar, FALSE);
          }
          callback(ScrubPhase::end, frac);
          return 0;
        }
        break;
      }
      case WM_CAPTURECHANGED: {
        ScrubCallback callback;
        double frac = 0.0;
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          if (self->dragging) {
            self->dragging = false;
            frac = self->drag_fraction;
            callback = self->on_scrub;
          }
        }
        if (callback) {
#if defined(MEDIAFLOW_HAS_VULKAN)
          if (self->vulkan_attached) {
            self->refresh_vulkan_overlay_ui_thread(hwnd);
            self->represent_vulkan_overlay(hwnd);
          } else
#endif
          {
            RECT client{};
            GetClientRect(hwnd, &client);
            RECT bar = scrub_bar_rect(client);
            InvalidateRect(hwnd, &bar, FALSE);
          }
          callback(ScrubPhase::end, frac);
        }
        return 0;
      }
      case WM_KEYDOWN: {
        KeyCallback callback;
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          callback = self->on_key;
        }
        // 回调在锁外执行：宿主可能同步等待播放器命令。
        if (callback) {
          callback(static_cast<std::uint32_t>(wparam));
        }
        return 0;
      }
      case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC device = BeginPaint(hwnd, &paint);
#if defined(MEDIAFLOW_HAS_VULKAN)
        if (self->vulkan_attached) {
          // Vulkan SwapChain 接管绘制，避免 GDI 覆盖画面造成闪烁。
          EndPaint(hwnd, &paint);
          return 0;
        }
#endif
        RECT client{};
        GetClientRect(hwnd, &client);
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          if (self->front.empty()) {
            PatBlt(device, 0, 0, client.right, client.bottom, BLACKNESS);
          } else {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = static_cast<LONG>(self->front_width);
            info.bmiHeader.biHeight = -static_cast<LONG>(self->front_height);
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(device, HALFTONE);
            StretchDIBits(device, 0, 0, client.right, client.bottom, 0, 0,
                          static_cast<int>(self->front_width),
                          static_cast<int>(self->front_height), self->front.data(), &info,
                          DIB_RGB_COLORS, SRCCOPY);
          }
        }
        self->draw_overlay(device);
        self->draw_scrubber(device, client);
        EndPaint(hwnd, &paint);
        return 0;
      }
      case WM_NCDESTROY: {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
      }
      default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
  }

  DesktopWindowConfig config;
  mutable std::mutex mutex;
  HWND hwnd = nullptr;
  bool open = false;
  KeyCallback on_key;
  OverlayProvider overlay;
  ProgressProvider progress_provider;
  ScrubCallback on_scrub;
  bool dragging = false;
  bool hovering_bar = false;
  double drag_fraction = 0.0;
  HFONT font = nullptr;
  HFONT bar_font = nullptr;
  std::vector<std::uint8_t> front;
  std::vector<std::uint8_t> back;
  std::uint32_t front_width = 0;
  std::uint32_t front_height = 0;
  std::uint32_t back_width = 0;
  std::uint32_t back_height = 0;
  std::uint64_t sequence = 0;

#if defined(MEDIAFLOW_HAS_VULKAN)
  std::mutex vulkan_mutex;
  bool vulkan_attached = false;
  VkInstance vk_instance = VK_NULL_HANDLE;
  VkSurfaceKHR vk_surface = VK_NULL_HANDLE;
  std::unique_ptr<vulkan::VulkanSwapchain> vulkan_swapchain;
  HMONITOR last_monitor = nullptr;
  bool display_color_initialized = false;
  vulkan::DisplayColorTransform cached_display_color{};

  // UI 线程专属 DIB 缓存
  HDC overlay_dc = nullptr;
  HBITMAP overlay_bmp = nullptr;
  HGDIOBJ overlay_old_bmp = nullptr;
  std::uint8_t* overlay_dib_bits = nullptr;
  std::uint32_t overlay_dib_w = 0;
  std::uint32_t overlay_dib_h = 0;
  std::uint32_t last_ov_w = 0;
  std::uint32_t last_ov_h = 0;
  std::wstring last_ov_text;
  std::wstring last_ov_label;
  double last_ov_frac = -1.0;
  bool last_ov_dragging = false;
  bool last_ov_hovering = false;
  bool last_ov_has_prog = false;

  // 跨线程共享叠层快照（UI 线程写，present 线程读）
  std::mutex overlay_mutex;
  std::vector<std::uint8_t> overlay_pixels;
  std::uint32_t overlay_w = 0;
  std::uint32_t overlay_h = 0;
  std::uint64_t overlay_generation = 0;
#endif
};

DesktopWindow::DesktopWindow(DesktopWindowConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DesktopWindow::~DesktopWindow() {
#if defined(MEDIAFLOW_HAS_VULKAN)
  impl_->detach_vulkan();
#endif
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    hwnd = impl_->hwnd;
    impl_->open = false;
    impl_->hwnd = nullptr;
  }
  if (hwnd != nullptr) {
    DestroyWindow(hwnd);
  }
}

core::Status DesktopWindow::create() {
  if (impl_->config.width == 0 || impl_->config.height == 0 ||
      impl_->config.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
      impl_->config.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    return core::ErrorCode::invalid_argument;
  }
  if (Impl::register_class() == 0) {
    return core::ErrorCode::backend_creation_failed;
  }

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const DWORD style = WS_OVERLAPPEDWINDOW;
  RECT rectangle{0, 0, static_cast<LONG>(impl_->config.width),
                 static_cast<LONG>(impl_->config.height)};
  AdjustWindowRectEx(&rectangle, style, FALSE, 0);
  const wchar_t* title = impl_->config.title.empty() ? L"MediaFlow Preview"
                                                     : impl_->config.title.c_str();
  HWND hwnd = CreateWindowExW(0, kWindowClassName, title, style, CW_USEDEFAULT,
                              CW_USEDEFAULT, rectangle.right - rectangle.left,
                              rectangle.bottom - rectangle.top, nullptr, nullptr,
                              GetModuleHandleW(nullptr), impl_.get());
  if (hwnd == nullptr) {
    return core::ErrorCode::backend_creation_failed;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->hwnd = hwnd;
    impl_->open = true;
  }
  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);
  SetForegroundWindow(hwnd);
  SetFocus(hwnd);
  // 定时刷新左上角叠层，使读秒器在暂停时也能显示冻结读数。
  SetTimer(hwnd, kOverlayTimer, kOverlayIntervalMs, nullptr);
  return {};
}

void DesktopWindow::set_key_callback(KeyCallback callback) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->on_key = std::move(callback);
}

void DesktopWindow::set_overlay_provider(OverlayProvider provider) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->overlay = std::move(provider);
}

void DesktopWindow::set_progress_provider(ProgressProvider provider) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->progress_provider = std::move(provider);
}

void DesktopWindow::set_scrub_callback(ScrubCallback callback) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->on_scrub = std::move(callback);
}

#if defined(MEDIAFLOW_HAS_VULKAN)
core::Status DesktopWindow::attach_vulkan(vulkan::VulkanGpuContext& context) {
  if (!context.valid() || !context.swapchain_supported()) {
    return core::ErrorCode::not_ready;
  }
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->open || impl_->hwnd == nullptr) {
      return core::ErrorCode::not_ready;
    }
    hwnd = impl_->hwnd;
  }

  std::lock_guard<std::mutex> vlock(impl_->vulkan_mutex);
  if (impl_->vulkan_attached) {
    return {};
  }

  auto instance = static_cast<VkInstance>(context.native_instance());
  auto create_win32_surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
      vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
  if (instance == VK_NULL_HANDLE || create_win32_surface == nullptr) {
    return core::ErrorCode::backend_creation_failed;
  }

  VkWin32SurfaceCreateInfoKHR surf_info{};
  surf_info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
  surf_info.hinstance = GetModuleHandleW(nullptr);
  surf_info.hwnd = hwnd;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  if (create_win32_surface(instance, &surf_info, nullptr, &surface) != VK_SUCCESS ||
      surface == VK_NULL_HANDLE) {
    return core::ErrorCode::backend_creation_failed;
  }

  auto swapchain = std::make_unique<vulkan::VulkanSwapchain>(context, vk_handle_to_u64(surface));
  if (!swapchain->valid()) {
    auto destroy_surface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
        vkGetInstanceProcAddr(instance, "vkDestroySurfaceKHR"));
    if (destroy_surface != nullptr) {
      destroy_surface(instance, surface, nullptr);
    }
    return core::ErrorCode::backend_creation_failed;
  }

  impl_->vk_instance = instance;
  impl_->vk_surface = surface;
  impl_->vulkan_swapchain = std::move(swapchain);
  impl_->vulkan_attached = true;
  impl_->refresh_display_color_locked(hwnd);
  return {};
}

void DesktopWindow::release_vulkan_cached_frame() noexcept {
  std::lock_guard<std::mutex> vlock(impl_->vulkan_mutex);
  if (impl_->vulkan_swapchain) {
    impl_->vulkan_swapchain->release_cached_frame();
  }
}

void DesktopWindow::detach_vulkan() noexcept { impl_->detach_vulkan(); }

core::Status DesktopWindow::present_vulkan_frame(const core::FrameRef& frame, std::uint32_t rect_x,
                                                 std::uint32_t rect_y, std::uint32_t rect_w,
                                                 std::uint32_t rect_h) {
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->open || impl_->hwnd == nullptr) {
      return core::ErrorCode::shutting_down;
    }
    hwnd = impl_->hwnd;
  }
  const auto [vp_w, vp_h] = client_size();
  if (vp_w == 0 || vp_h == 0) {
    return {};
  }

  std::lock_guard<std::mutex> vlock(impl_->vulkan_mutex);
  if (!impl_->vulkan_attached || !impl_->vulkan_swapchain) {
    return core::ErrorCode::not_ready;
  }
  impl_->refresh_display_color_locked(hwnd);

  std::lock_guard<std::mutex> olock(impl_->overlay_mutex);
  vulkan::OverlayBitmap ov{};
  const vulkan::OverlayBitmap* ov_ptr = nullptr;
  if (!impl_->overlay_pixels.empty() && impl_->overlay_w > 0 && impl_->overlay_h > 0) {
    ov.bgra = impl_->overlay_pixels.data();
    ov.width = impl_->overlay_w;
    ov.height = impl_->overlay_h;
    ov.generation = impl_->overlay_generation;
    ov_ptr = &ov;
  }
  return impl_->vulkan_swapchain->present(frame, vp_w, vp_h, rect_x, rect_y, rect_w, rect_h,
                                          impl_->cached_display_color, ov_ptr);
}
#endif

int DesktopWindow::run_message_loop() {
  MSG message{};
  BOOL result = 0;
  while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  return result == -1 ? -1 : static_cast<int>(message.wParam);
}

void DesktopWindow::close() noexcept {
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->open) {
      hwnd = impl_->hwnd;
    }
  }
  if (hwnd != nullptr) {
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
  }
}

bool DesktopWindow::is_open() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->open && impl_->hwnd != nullptr;
}

std::pair<std::uint32_t, std::uint32_t> DesktopWindow::client_size() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->hwnd != nullptr) {
    RECT client{};
    if (GetClientRect(impl_->hwnd, &client)) {
      return {static_cast<std::uint32_t>(std::max<LONG>(0, client.right)),
              static_cast<std::uint32_t>(std::max<LONG>(0, client.bottom))};
    }
  }
  return {impl_->config.width, impl_->config.height};
}

core::Status DesktopPresenter::present(const core::VideoToken& /*token*/,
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
  if (texture->width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
      texture->height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    return core::ErrorCode::invalid_argument;
  }
  return submit_pixels(static_cast<const std::uint8_t*>(texture->native_texture),
                       texture->width, texture->height,
                       texture->format == hal::PixelFormat::rgba8);
}

core::Status DesktopPresenter::present_bgra(const std::uint8_t* pixels, std::uint32_t width,
                                            std::uint32_t height) {
  if (pixels == nullptr || width == 0 || height == 0) {
    return core::ErrorCode::invalid_argument;
  }
  return submit_pixels(pixels, width, height, false);
}

core::Status DesktopPresenter::submit_pixels(const std::uint8_t* source, std::uint32_t width,
                                             std::uint32_t height, bool swap_red_blue) {
  HWND hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(window_.impl_->mutex);
    auto& impl = *window_.impl_;
    if (!impl.open || impl.hwnd == nullptr) {
      return core::ErrorCode::shutting_down;
    }

    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4;
    impl.back.resize(bytes);
    if (!swap_red_blue) {
      std::memcpy(impl.back.data(), source, bytes);
    } else {
      for (std::size_t index = 0; index < bytes; index += 4) {
        impl.back[index] = source[index + 2];
        impl.back[index + 1] = source[index + 1];
        impl.back[index + 2] = source[index];
        impl.back[index + 3] = source[index + 3];
      }
    }
    impl.back_width = width;
    impl.back_height = height;

    impl.front.swap(impl.back);
    std::swap(impl.front_width, impl.back_width);
    std::swap(impl.front_height, impl.back_height);
    ++impl.sequence;
    hwnd = impl.hwnd;
  }

  if (!PostMessageW(hwnd, kPresentMessage, 0, 0)) {
    return core::ErrorCode::render_failed;
  }
  return {};
}

DesktopPresenter::Snapshot DesktopPresenter::snapshot() const {
  std::lock_guard<std::mutex> lock(window_.impl_->mutex);
  const auto& impl = *window_.impl_;
  return Snapshot{impl.front_width, impl.front_height, impl.sequence, impl.front};
}

}  // namespace mediaflow::platform::windows
