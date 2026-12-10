// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/win32_window.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include <windows.h>
#include <windowsx.h>

#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::windows {
namespace {

constexpr wchar_t kWindowClassName[] = L"MediaFlowDesktopPreview";
constexpr UINT kPresentMessage = WM_APP + 1;
constexpr UINT_PTR kOverlayTimer = 1;
constexpr UINT kOverlayIntervalMs = 16;
// 左上角叠层区域：读秒器刷新只重绘这一块，避免整帧重传。
constexpr RECT kOverlayRegion{8, 6, 320, 44};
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

}  // namespace

struct DesktopWindow::Impl {
  explicit Impl(DesktopWindowConfig window_config) : config(std::move(window_config)) {}

  ~Impl() {
    if (font != nullptr) {
      DeleteObject(font);
    }
    if (bar_font != nullptr) {
      DeleteObject(bar_font);
    }
  }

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
        {
          std::lock_guard<std::mutex> lock(self->mutex);
          self->open = false;
          self->hwnd = nullptr;
        }
        KillTimer(hwnd, kOverlayTimer);
        PostQuitMessage(0);
        return 0;
      }
      case WM_SIZE: {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      case kPresentMessage: {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      case WM_TIMER: {
        // 叠层与进度条按名义帧间隔局部刷新，避免整帧重传。
        if (wparam == kOverlayTimer) {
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
            RECT bar = scrub_bar_rect(client);
            InvalidateRect(hwnd, &bar, FALSE);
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
          RECT bar = scrub_bar_rect(client);
          InvalidateRect(hwnd, &bar, FALSE);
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
          RECT bar = scrub_bar_rect(client);
          InvalidateRect(hwnd, &bar, FALSE);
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
          RECT client{};
          GetClientRect(hwnd, &client);
          RECT bar = scrub_bar_rect(client);
          InvalidateRect(hwnd, &bar, FALSE);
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
};

DesktopWindow::DesktopWindow(DesktopWindowConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

DesktopWindow::~DesktopWindow() {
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
