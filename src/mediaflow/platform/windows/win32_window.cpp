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

#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::windows {
namespace {

constexpr wchar_t kWindowClassName[] = L"MediaFlowDesktopPreview";
constexpr UINT kPresentMessage = WM_APP + 1;
constexpr UINT_PTR kOverlayTimer = 1;
constexpr UINT kOverlayIntervalMs = 16;
// 左上角叠层区域：读秒器刷新只重绘这一块，避免整帧重传。
constexpr RECT kOverlayRegion{8, 6, 320, 44};

}  // namespace

struct DesktopWindow::Impl {
  explicit Impl(DesktopWindowConfig window_config) : config(std::move(window_config)) {}

  ~Impl() {
    if (font != nullptr) {
      DeleteObject(font);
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
        // 叠层按名义帧间隔刷新：只重绘左上角小块，播放暂停时也能显示冻结读数。
        if (wparam == kOverlayTimer) {
          RECT region = kOverlayRegion;
          InvalidateRect(hwnd, &region, FALSE);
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
  HFONT font = nullptr;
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
