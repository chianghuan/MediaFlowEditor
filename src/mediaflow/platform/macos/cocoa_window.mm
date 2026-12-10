// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/macos/cocoa_window.hpp"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

#include "mediaflow/hal/renderer.hpp"

@class MediaFlowPreviewView;
@class MediaFlowWindowDelegate;
@class MediaFlowAppDelegate;

namespace mediaflow::platform::macos {
namespace {

constexpr NSTimeInterval kOverlayIntervalSeconds = 0.05;
constexpr CGFloat kOverlayRegionWidth = 320.0;
constexpr CGFloat kOverlayRegionHeight = 48.0;

// macOS 虚拟键码（与 Carbon/HIToolbox Events.h 一致，避免引入 Carbon 头文件）。
constexpr unsigned short kMacKeyCodeSpace = 49;
constexpr unsigned short kMacKeyCodeLeftArrow = 123;
constexpr unsigned short kMacKeyCodeRightArrow = 124;

std::optional<DesktopKey> translate_key_event(NSEvent* event) {
  const NSEventModifierFlags modifiers =
      [event modifierFlags] & NSEventModifierFlagDeviceIndependentFlagsMask;
  if ((modifiers & (NSEventModifierFlagCommand | NSEventModifierFlagControl |
                    NSEventModifierFlagOption)) != 0) {
    return std::nullopt;
  }

  const unsigned short code = [event keyCode];
  if (code == kMacKeyCodeSpace) {
    return [event isARepeat] ? std::nullopt : std::optional<DesktopKey>(DesktopKey::space);
  }
  if (code == kMacKeyCodeLeftArrow) {
    return DesktopKey::left;
  }
  if (code == kMacKeyCodeRightArrow) {
    return DesktopKey::right;
  }

  NSString* chars = [[event charactersIgnoringModifiers] lowercaseString];
  if (chars == nil || [chars length] == 0) {
    return std::nullopt;
  }
  const unichar ch = [chars characterAtIndex:0];
  if (ch == 'r') {
    return [event isARepeat] ? std::nullopt : std::optional<DesktopKey>(DesktopKey::r);
  }
  if (ch == 's') {
    return [event isARepeat] ? std::nullopt : std::optional<DesktopKey>(DesktopKey::s);
  }
  if (ch == 'm') {
    return [event isARepeat] ? std::nullopt : std::optional<DesktopKey>(DesktopKey::m);
  }
  return std::nullopt;
}

void wake_app_runloop() {
  NSEvent* wakeup = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                       location:NSZeroPoint
                                  modifierFlags:0
                                      timestamp:0
                                   windowNumber:0
                                        context:nil
                                        subtype:0
                                          data1:0
                                          data2:0];
  if (wakeup != nil) {
    [NSApp postEvent:wakeup atStart:YES];
  }
}

void ensure_menu_bar() {
  if ([NSApp mainMenu] != nil) {
    return;
  }
  NSMenu* main_menu = [[NSMenu alloc] init];

  NSMenuItem* app_menu_item = [[NSMenuItem alloc] init];
  NSMenu* app_menu = [[NSMenu alloc] initWithTitle:@"MediaFlow"];
  [app_menu addItemWithTitle:@"Quit MediaFlow Preview"
                      action:@selector(terminate:)
               keyEquivalent:@"q"];
  [app_menu_item setSubmenu:app_menu];
  [main_menu addItem:app_menu_item];

  NSMenuItem* window_menu_item = [[NSMenuItem alloc] init];
  NSMenu* window_menu = [[NSMenu alloc] initWithTitle:@"Window"];
  [window_menu addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
  [window_menu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
  [window_menu_item setSubmenu:window_menu];
  [main_menu addItem:window_menu_item];

  [NSApp setMainMenu:main_menu];
}

}  // namespace

struct DesktopWindowImpl {
  explicit DesktopWindowImpl(DesktopWindowConfig window_config)
      : config(std::move(window_config)),
        client_width(config.width),
        client_height(config.height) {}

  void request_redraw_main_thread();
  void request_overlay_redraw_main_thread();
  void handle_window_resized_main_thread(std::uint32_t width, std::uint32_t height);
  void handle_window_will_close_main_thread();
  void close_window_main_thread();
  void draw_frame_and_overlay(NSRect bounds, NSRect dirty_rect);
  void dispatch_key(DesktopKey key);

  DesktopWindowConfig config;
  mutable std::mutex mutex;
  NSWindow* window = nil;
  MediaFlowPreviewView* view = nil;
  MediaFlowWindowDelegate* window_delegate = nil;
  MediaFlowAppDelegate* app_delegate = nil;
  NSTimer* overlay_timer = nil;
  CGColorSpaceRef color_space = nullptr;
  CGImageRef cached_image = nullptr;
  std::uint64_t cached_sequence = 0;
  bool open = false;
  bool close_requested = false;
  bool running_loop = false;
  std::uint32_t client_width = 0;
  std::uint32_t client_height = 0;
  std::atomic<bool> present_pending{false};
  DesktopWindow::KeyCallback on_key;
  DesktopWindow::OverlayProvider overlay;
  std::vector<std::uint8_t> front;
  std::vector<std::uint8_t> back;
  std::uint32_t front_width = 0;
  std::uint32_t front_height = 0;
  std::uint32_t back_width = 0;
  std::uint32_t back_height = 0;
  std::uint64_t sequence = 0;
};

}  // namespace mediaflow::platform::macos

@interface MediaFlowPreviewView : NSView {
 @private
  std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl> impl_;
}
- (instancetype)initWithFrame:(NSRect)frameRect
                         impl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl;
- (void)onOverlayTimer:(NSTimer*)timer;
@end

@implementation MediaFlowPreviewView

- (instancetype)initWithFrame:(NSRect)frameRect
                         impl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl {
  self = [super initWithFrame:frameRect];
  if (self != nil) {
    impl_ = std::move(impl);
  }
  return self;
}

- (BOOL)isOpaque {
  return YES;
}

- (BOOL)acceptsFirstResponder {
  return YES;
}

- (void)drawRect:(NSRect)dirtyRect {
  auto locked = impl_.lock();
  if (!locked) {
    [[NSColor blackColor] setFill];
    NSRectFill(dirtyRect);
    return;
  }
  locked->draw_frame_and_overlay([self bounds], dirtyRect);
}

- (void)keyDown:(NSEvent*)event {
  const auto key = mediaflow::platform::macos::translate_key_event(event);
  if (key.has_value()) {
    auto locked = impl_.lock();
    if (locked) {
      locked->dispatch_key(*key);
    }
    return;
  }
  [super keyDown:event];
}

- (void)onOverlayTimer:(NSTimer*)timer {
  (void)timer;
  auto locked = impl_.lock();
  if (locked) {
    locked->request_overlay_redraw_main_thread();
  }
}

@end

@interface MediaFlowWindowDelegate : NSObject <NSWindowDelegate> {
 @private
  std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl> impl_;
}
- (instancetype)initWithImpl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl;
@end

@implementation MediaFlowWindowDelegate

- (instancetype)initWithImpl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl {
  self = [super init];
  if (self != nil) {
    impl_ = std::move(impl);
  }
  return self;
}

- (void)windowDidResize:(NSNotification*)notification {
  NSWindow* window = [notification object];
  if (window == nil || [window contentView] == nil) {
    return;
  }
  const NSSize size = [[window contentView] bounds].size;
  const std::uint32_t width = static_cast<std::uint32_t>(std::max<CGFloat>(1.0, size.width));
  const std::uint32_t height = static_cast<std::uint32_t>(std::max<CGFloat>(1.0, size.height));
  auto locked = impl_.lock();
  if (locked) {
    locked->handle_window_resized_main_thread(width, height);
  }
}

- (void)windowWillClose:(NSNotification*)notification {
  (void)notification;
  auto locked = impl_.lock();
  if (locked) {
    locked->handle_window_will_close_main_thread();
  }
}

@end

@interface MediaFlowAppDelegate : NSObject <NSApplicationDelegate> {
 @private
  std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl> impl_;
}
- (instancetype)initWithImpl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl;
@end

@implementation MediaFlowAppDelegate

- (instancetype)initWithImpl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl {
  self = [super init];
  if (self != nil) {
    impl_ = std::move(impl);
  }
  return self;
}

// 拦截 Cmd+Q：先关闭窗口并退出事件循环，让 main() 正常执行 detach_surface() 与排空统计。
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
  (void)sender;
  auto locked = impl_.lock();
  if (locked) {
    locked->close_window_main_thread();
  }
  return NSTerminateCancel;
}

@end

namespace mediaflow::platform::macos {

void DesktopWindowImpl::request_redraw_main_thread() {
  MediaFlowPreviewView* target_view = nil;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!open) {
      return;
    }
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplay:YES];
  }
}

void DesktopWindowImpl::request_overlay_redraw_main_thread() {
  MediaFlowPreviewView* target_view = nil;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!open || !overlay) {
      return;
    }
    target_view = view;
  }
  if (target_view != nil) {
    const NSRect bounds = [target_view bounds];
    const CGFloat y = std::max<CGFloat>(0.0, bounds.size.height - kOverlayRegionHeight);
    [target_view setNeedsDisplayInRect:NSMakeRect(0.0, y, kOverlayRegionWidth, kOverlayRegionHeight)];
  }
}

void DesktopWindowImpl::handle_window_resized_main_thread(std::uint32_t width,
                                                            std::uint32_t height) {
  MediaFlowPreviewView* target_view = nil;
  {
    std::lock_guard<std::mutex> lock(mutex);
    client_width = width;
    client_height = height;
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplay:YES];
  }
}

void DesktopWindowImpl::handle_window_will_close_main_thread() {
  NSTimer* timer_to_stop = nil;
  bool should_stop_loop = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    open = false;
    close_requested = true;
    timer_to_stop = overlay_timer;
    overlay_timer = nil;
    should_stop_loop = running_loop;
  }
  if (timer_to_stop != nil) {
    [timer_to_stop invalidate];
  }
  if (should_stop_loop) {
    [NSApp stop:nil];
    wake_app_runloop();
  }
}

void DesktopWindowImpl::close_window_main_thread() {
  NSWindow* target_window = nil;
  NSTimer* timer_to_stop = nil;
  bool should_stop_loop = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    open = false;
    close_requested = true;
    target_window = window;
    timer_to_stop = overlay_timer;
    overlay_timer = nil;
    should_stop_loop = running_loop;
  }
  if (timer_to_stop != nil) {
    [timer_to_stop invalidate];
  }
  if (target_window != nil && [target_window isVisible]) {
    [target_window close];
  } else if (should_stop_loop) {
    [NSApp stop:nil];
    wake_app_runloop();
  }
}

void DesktopWindowImpl::draw_frame_and_overlay(NSRect bounds, NSRect dirty_rect) {
  CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
  if (ctx == nullptr) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(mutex);
    if (front.empty() || front_width == 0 || front_height == 0) {
      [[NSColor blackColor] setFill];
      NSRectFill(dirty_rect);
    } else {
      if (color_space == nullptr) {
        color_space = CGColorSpaceCreateDeviceRGB();
      }
      if (cached_image == nullptr || cached_sequence != sequence) {
        if (cached_image != nullptr) {
          CGImageRelease(cached_image);
          cached_image = nullptr;
        }
        CGDataProviderRef provider =
            CGDataProviderCreateWithData(nullptr, front.data(), front.size(), nullptr);
        if (provider != nullptr) {
          const CGBitmapInfo bitmap_info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                           static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst);
          cached_image = CGImageCreate(front_width, front_height, 8, 32,
                                       static_cast<std::size_t>(front_width) * 4, color_space,
                                       bitmap_info, provider, nullptr, false,
                                       kCGRenderingIntentDefault);
          cached_sequence = sequence;
          CGDataProviderRelease(provider);
        }
      }
      if (cached_image != nullptr) {
        const bool same_size =
            static_cast<std::uint32_t>(bounds.size.width) == front_width &&
            static_cast<std::uint32_t>(bounds.size.height) == front_height;
        CGContextSetInterpolationQuality(ctx,
                                         same_size ? kCGInterpolationNone : kCGInterpolationLow);
        CGContextDrawImage(ctx, NSRectToCGRect(bounds), cached_image);
      }
    }
  }

  // 叠层文本在锁外取值：宿主回调可能跨线程读取播放器状态。
  DesktopWindow::OverlayProvider provider;
  {
    std::lock_guard<std::mutex> lock(mutex);
    provider = overlay;
  }
  if (!provider) {
    return;
  }
  const std::string text = provider();
  if (text.empty()) {
    return;
  }

  NSString* ns_text = [NSString stringWithUTF8String:text.c_str()];
  if (ns_text == nil) {
    return;
  }
  NSFont* font = [NSFont monospacedDigitSystemFontOfSize:18.0 weight:NSFontWeightSemibold];
  NSDictionary<NSAttributedStringKey, id>* shadow_attrs = @{
    NSFontAttributeName : font,
    NSForegroundColorAttributeName : [NSColor blackColor],
  };
  NSDictionary<NSAttributedStringKey, id>* fg_attrs = @{
    NSFontAttributeName : font,
    NSForegroundColorAttributeName : [NSColor whiteColor],
  };
  const NSSize text_size = [ns_text sizeWithAttributes:fg_attrs];
  const CGFloat y = std::max<CGFloat>(4.0, bounds.size.height - text_size.height - 10.0);
  [ns_text drawAtPoint:NSMakePoint(11.0, y - 1.0) withAttributes:shadow_attrs];
  [ns_text drawAtPoint:NSMakePoint(10.0, y) withAttributes:fg_attrs];
}

void DesktopWindowImpl::dispatch_key(DesktopKey key) {
  DesktopWindow::KeyCallback callback;
  {
    std::lock_guard<std::mutex> lock(mutex);
    callback = on_key;
  }
  // 回调在锁外执行：宿主可能同步等待播放器命令。
  if (callback) {
    callback(key);
  }
}

DesktopWindow::DesktopWindow(DesktopWindowConfig config)
    : impl_(std::make_shared<DesktopWindowImpl>(std::move(config))) {}

DesktopWindow::~DesktopWindow() {
  @autoreleasepool {
    close();
    if ([NSThread isMainThread]) {
      NSWindow* window_to_close = nil;
      NSTimer* timer_to_stop = nil;
      CGColorSpaceRef cs = nullptr;
      CGImageRef img = nullptr;
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        timer_to_stop = impl_->overlay_timer;
        impl_->overlay_timer = nil;
        window_to_close = impl_->window;
        impl_->window = nil;
        impl_->view = nil;
        impl_->window_delegate = nil;
        img = impl_->cached_image;
        impl_->cached_image = nullptr;
        cs = impl_->color_space;
        impl_->color_space = nullptr;
      }
      if (timer_to_stop != nil) {
        [timer_to_stop invalidate];
      }
      if (window_to_close != nil) {
        [window_to_close setDelegate:nil];
        [window_to_close close];
      }
      if (img != nullptr) {
        CGImageRelease(img);
      }
      if (cs != nullptr) {
        CGColorSpaceRelease(cs);
      }
      if ([NSApp delegate] == impl_->app_delegate) {
        [NSApp setDelegate:nil];
      }
      impl_->app_delegate = nil;
    } else {
      CGColorSpaceRef cs = nullptr;
      CGImageRef img = nullptr;
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        img = impl_->cached_image;
        impl_->cached_image = nullptr;
        cs = impl_->color_space;
        impl_->color_space = nullptr;
      }
      if (img != nullptr) {
        CGImageRelease(img);
      }
      if (cs != nullptr) {
        CGColorSpaceRelease(cs);
      }
    }
  }
}

core::Status DesktopWindow::create() {
  if (impl_->config.width == 0 || impl_->config.height == 0 ||
      impl_->config.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
      impl_->config.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    ensure_menu_bar();

    const NSRect content_rect = NSMakeRect(0.0, 0.0, static_cast<CGFloat>(impl_->config.width),
                                           static_cast<CGFloat>(impl_->config.height));
    const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    NSWindow* window = [[NSWindow alloc] initWithContentRect:content_rect
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    if (window == nil) {
      return core::ErrorCode::backend_creation_failed;
    }

    [window setReleasedWhenClosed:NO];
    const std::string& raw_title = impl_->config.title;
    NSString* title = raw_title.empty() ? @"MediaFlow Preview"
                                        : [NSString stringWithUTF8String:raw_title.c_str()];
    if (title == nil) {
      title = @"MediaFlow Preview";
    }
    [window setTitle:title];
    [window setBackgroundColor:[NSColor blackColor]];
    [window center];

    MediaFlowPreviewView* view = [[MediaFlowPreviewView alloc] initWithFrame:content_rect
                                                                        impl:impl_];
    MediaFlowWindowDelegate* win_delegate = [[MediaFlowWindowDelegate alloc] initWithImpl:impl_];
    MediaFlowAppDelegate* app_delegate = [[MediaFlowAppDelegate alloc] initWithImpl:impl_];
    [window setContentView:view];
    [window setDelegate:win_delegate];
    [NSApp setDelegate:app_delegate];

    const NSSize actual_size = [view bounds].size;
    const std::uint32_t actual_width =
        static_cast<std::uint32_t>(std::max<CGFloat>(1.0, actual_size.width));
    const std::uint32_t actual_height =
        static_cast<std::uint32_t>(std::max<CGFloat>(1.0, actual_size.height));

    NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:kOverlayIntervalSeconds
                                                      target:view
                                                    selector:@selector(onOverlayTimer:)
                                                    userInfo:nil
                                                     repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->window = window;
      impl_->view = view;
      impl_->window_delegate = win_delegate;
      impl_->app_delegate = app_delegate;
      impl_->overlay_timer = timer;
      impl_->client_width = actual_width;
      impl_->client_height = actual_height;
      impl_->open = true;
      impl_->close_requested = false;
    }

    [window makeKeyAndOrderFront:nil];
    [window makeFirstResponder:view];
    if (@available(macOS 14.0, *)) {
      [NSApp activate];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    }
  }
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
  @autoreleasepool {
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (!impl_->open || impl_->close_requested || impl_->window == nil) {
        return 0;
      }
      impl_->running_loop = true;
    }

    [NSApp run];

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->running_loop = false;
    }
  }
  return 0;
}

void DesktopWindow::close() noexcept {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->open = false;
    impl_->close_requested = true;
  }
  if ([NSThread isMainThread]) {
    impl_->close_window_main_thread();
  } else {
    std::weak_ptr<DesktopWindowImpl> weak = impl_;
    dispatch_async(dispatch_get_main_queue(), ^{
      auto locked = weak.lock();
      if (locked) {
        locked->close_window_main_thread();
      }
    });
  }
}

bool DesktopWindow::is_open() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->open && impl_->window != nil;
}

std::pair<std::uint32_t, std::uint32_t> DesktopWindow::client_size() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return {impl_->client_width, impl_->client_height};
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
  {
    std::lock_guard<std::mutex> lock(window_.impl_->mutex);
    auto& impl = *window_.impl_;
    if (!impl.open || impl.window == nil) {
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

    if (impl.cached_image != nullptr) {
      CGImageRelease(impl.cached_image);
      impl.cached_image = nullptr;
    }
    impl.front.swap(impl.back);
    std::swap(impl.front_width, impl.back_width);
    std::swap(impl.front_height, impl.back_height);
    ++impl.sequence;
  }

  if (!window_.impl_->present_pending.exchange(true, std::memory_order_acq_rel)) {
    std::weak_ptr<DesktopWindowImpl> weak = window_.impl_;
    dispatch_async(dispatch_get_main_queue(), ^{
      auto locked = weak.lock();
      if (!locked) {
        return;
      }
      locked->present_pending.store(false, std::memory_order_release);
      locked->request_redraw_main_thread();
    });
  }
  return {};
}

DesktopPresenter::Snapshot DesktopPresenter::snapshot() const {
  std::lock_guard<std::mutex> lock(window_.impl_->mutex);
  const auto& impl = *window_.impl_;
  return Snapshot{impl.front_width, impl.front_height, impl.sequence, impl.front};
}

}  // namespace mediaflow::platform::macos
