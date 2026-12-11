// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/macos/cocoa_window.hpp"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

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
#include "mediaflow/platform/apple/metal_color_convert_shaders.hpp"

@class MediaFlowPreviewView;
@class MediaFlowOverlayView;
@class MediaFlowWindowDelegate;
@class MediaFlowAppDelegate;

namespace mediaflow::platform::macos {
namespace {

constexpr NSTimeInterval kOverlayIntervalSeconds = 1.0 / 60.0;
constexpr CGFloat kOverlayRegionWidth = 320.0;
constexpr CGFloat kOverlayRegionHeight = 48.0;
// 底部进度条几何参数（AppKit 默认左下角原点坐标系：y ∈ [0, kScrubBarHeight]）。
constexpr CGFloat kScrubBarHeight = 44.0;
constexpr CGFloat kScrubPadX = 16.0;
constexpr CGFloat kScrubTrackCenterY = 14.0;
constexpr CGFloat kScrubTrackHeight = 6.0;
constexpr CGFloat kScrubThumbRadius = 7.0;
constexpr CGFloat kScrubThumbActiveRadius = 9.0;

NSRect scrub_bar_rect(NSRect bounds) noexcept {
  const CGFloat bar_h = std::min<CGFloat>(kScrubBarHeight, std::max<CGFloat>(0.0, bounds.size.height));
  return NSMakeRect(0.0, 0.0, std::max<CGFloat>(0.0, bounds.size.width), bar_h);
}

bool point_in_scrub_bar(NSPoint pt, NSRect bounds) noexcept {
  const NSRect bar = scrub_bar_rect(bounds);
  return pt.x >= bar.origin.x && pt.x <= bar.origin.x + bar.size.width && pt.y >= bar.origin.y &&
         pt.y <= bar.origin.y + bar.size.height;
}

double x_to_fraction(CGFloat x, CGFloat view_width) noexcept {
  const CGFloat left = kScrubPadX;
  const CGFloat right = std::max<CGFloat>(left + 1.0, view_width - kScrubPadX);
  const double raw = static_cast<double>(x - left) / static_cast<double>(right - left);
  return std::clamp(raw, 0.0, 1.0);
}

NSColor* rgb_color(int r, int g, int b) {
  return [NSColor colorWithSRGBRed:static_cast<CGFloat>(r) / 255.0
                             green:static_cast<CGFloat>(g) / 255.0
                              blue:static_cast<CGFloat>(b) / 255.0
                             alpha:1.0];
}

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
  void invalidate_cursor_rects_main_thread();
  void handle_window_resized_main_thread(std::uint32_t width, std::uint32_t height);
  void handle_window_will_close_main_thread();
  void handle_window_resign_key_main_thread();
  void close_window_main_thread();
  void draw_frame_and_overlay(NSRect bounds, NSRect dirty_rect);
  void draw_overlay(NSRect bounds);
  void draw_scrubber(NSRect bounds);
  void dispatch_key(DesktopKey key);
  bool has_scrub_callback() const noexcept;
  bool handle_mouse_down_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_dragged_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_up_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_moved_main_thread(NSPoint pt, NSRect bounds);
  void handle_mouse_exited_main_thread(NSRect bounds);

  DesktopWindowConfig config;
  mutable std::mutex mutex;
  NSWindow* window = nil;
  MediaFlowPreviewView* view = nil;
  MediaFlowOverlayView* overlay_view = nil;
  CAMetalLayer* metal_layer = nil;
  id<MTLRenderPipelineState> metal_present_pso = nil;
  id<MTLSamplerState> metal_present_sampler = nil;
  bool metal_active = false;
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
  DesktopWindow::ProgressProvider progress_provider;
  DesktopWindow::ScrubCallback on_scrub;
  bool dragging = false;
  bool hovering_bar = false;
  double drag_fraction = 0.0;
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
  NSTrackingArea* tracking_area_;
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
    tracking_area_ = nil;
  }
  return self;
}

- (BOOL)isOpaque {
  return YES;
}

- (BOOL)acceptsFirstResponder {
  return YES;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
  (void)event;
  return YES;
}

- (void)updateTrackingAreas {
  if (tracking_area_ != nil) {
    [self removeTrackingArea:tracking_area_];
    tracking_area_ = nil;
  }
  const NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                     NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect;
  tracking_area_ = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                                options:opts
                                                  owner:self
                                               userInfo:nil];
  [self addTrackingArea:tracking_area_];
  [super updateTrackingAreas];
}

- (void)resetCursorRects {
  [super resetCursorRects];
  auto locked = impl_.lock();
  if (locked && locked->has_scrub_callback()) {
    const NSRect bar = mediaflow::platform::macos::scrub_bar_rect([self bounds]);
    if (bar.size.width > 0.0 && bar.size.height > 0.0) {
      [self addCursorRect:bar cursor:[NSCursor pointingHandCursor]];
    }
  }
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

- (void)mouseDown:(NSEvent*)event {
  [[self window] makeFirstResponder:self];
  auto locked = impl_.lock();
  if (locked) {
    const NSPoint pt = [self convertPoint:[event locationInWindow] fromView:nil];
    if (locked->handle_mouse_down_main_thread(pt, [self bounds])) {
      return;
    }
  }
  [super mouseDown:event];
}

- (void)mouseDragged:(NSEvent*)event {
  auto locked = impl_.lock();
  if (locked) {
    const NSPoint pt = [self convertPoint:[event locationInWindow] fromView:nil];
    locked->handle_mouse_dragged_main_thread(pt, [self bounds]);
  }
}

- (void)mouseUp:(NSEvent*)event {
  auto locked = impl_.lock();
  if (locked) {
    const NSPoint pt = [self convertPoint:[event locationInWindow] fromView:nil];
    locked->handle_mouse_up_main_thread(pt, [self bounds]);
  }
}

- (void)mouseMoved:(NSEvent*)event {
  auto locked = impl_.lock();
  if (locked) {
    const NSPoint pt = [self convertPoint:[event locationInWindow] fromView:nil];
    locked->handle_mouse_moved_main_thread(pt, [self bounds]);
  }
}

- (void)mouseExited:(NSEvent*)event {
  (void)event;
  auto locked = impl_.lock();
  if (locked) {
    locked->handle_mouse_exited_main_thread([self bounds]);
  }
}

- (void)onOverlayTimer:(NSTimer*)timer {
  (void)timer;
  auto locked = impl_.lock();
  if (locked) {
    locked->request_overlay_redraw_main_thread();
  }
}

@end

@interface MediaFlowOverlayView : NSView {
 @private
  std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl> impl_;
}
- (instancetype)initWithFrame:(NSRect)frameRect
                         impl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl;
@end

@implementation MediaFlowOverlayView

- (instancetype)initWithFrame:(NSRect)frameRect
                         impl:(std::weak_ptr<mediaflow::platform::macos::DesktopWindowImpl>)impl {
  self = [super initWithFrame:frameRect];
  if (self != nil) {
    impl_ = std::move(impl);
  }
  return self;
}

- (BOOL)isOpaque {
  return NO;
}

- (NSView*)hitTest:(NSPoint)point {
  (void)point;
  // 鼠标事件全部透传给底层的 MediaFlowPreviewView 处理。
  return nil;
}

- (void)drawRect:(NSRect)dirtyRect {
  (void)dirtyRect;
  auto locked = impl_.lock();
  if (!locked) {
    return;
  }
  bool active = false;
  {
    std::lock_guard<std::mutex> lock(locked->mutex);
    active = locked->metal_active;
  }
  if (!active) {
    return;
  }
  const NSRect bounds = [self bounds];
  locked->draw_overlay(bounds);
  locked->draw_scrubber(bounds);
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

- (void)windowDidResignKey:(NSNotification*)notification {
  (void)notification;
  auto locked = impl_.lock();
  if (locked) {
    locked->handle_window_resign_key_main_thread();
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
  NSView* target_view = nil;
  bool has_overlay = false;
  bool has_bar = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!open) {
      return;
    }
    has_overlay = static_cast<bool>(overlay);
    has_bar = static_cast<bool>(progress_provider);
    if (!has_overlay && !has_bar) {
      return;
    }
    target_view = (metal_active && overlay_view != nil) ? static_cast<NSView*>(overlay_view)
                                                        : static_cast<NSView*>(view);
  }
  if (target_view != nil) {
    const NSRect bounds = [target_view bounds];
    if (has_overlay) {
      const CGFloat y = std::max<CGFloat>(0.0, bounds.size.height - kOverlayRegionHeight);
      [target_view setNeedsDisplayInRect:NSMakeRect(0.0, y, kOverlayRegionWidth, kOverlayRegionHeight)];
    }
    if (has_bar) {
      [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
    }
  }
}

void DesktopWindowImpl::invalidate_cursor_rects_main_thread() {
  NSWindow* target_window = nil;
  MediaFlowPreviewView* target_view = nil;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!open) {
      return;
    }
    target_window = window;
    target_view = view;
  }
  if (target_window != nil && target_view != nil) {
    [target_window invalidateCursorRectsForView:target_view];
  }
}

void DesktopWindowImpl::handle_window_resized_main_thread(std::uint32_t width,
                                                            std::uint32_t height) {
  NSWindow* target_window = nil;
  MediaFlowPreviewView* target_view = nil;
  CAMetalLayer* layer = nil;
  MediaFlowOverlayView* ov = nil;
  {
    std::lock_guard<std::mutex> lock(mutex);
    client_width = width;
    client_height = height;
    target_window = window;
    target_view = view;
    layer = metal_layer;
    ov = overlay_view;
  }
  if (target_window != nil && target_view != nil) {
    [target_window invalidateCursorRectsForView:target_view];
    if (layer != nil) {
      const CGFloat scale = [target_window backingScaleFactor];
      layer.frame = [target_view bounds];
      layer.contentsScale = scale > 0.0 ? scale : 1.0;
      layer.drawableSize = CGSizeMake(std::max<CGFloat>(1.0, width * layer.contentsScale),
                                      std::max<CGFloat>(1.0, height * layer.contentsScale));
    }
  }
  if (target_view != nil) {
    [target_view setNeedsDisplay:YES];
  }
  if (ov != nil) {
    [ov setNeedsDisplay:YES];
  }
}

void DesktopWindowImpl::handle_window_will_close_main_thread() {
  NSTimer* timer_to_stop = nil;
  bool should_stop_loop = false;
  DesktopWindow::ScrubCallback scrub_end;
  double end_frac = 0.0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    open = false;
    close_requested = true;
    timer_to_stop = overlay_timer;
    overlay_timer = nil;
    should_stop_loop = running_loop;
    if (dragging) {
      dragging = false;
      hovering_bar = false;
      end_frac = drag_fraction;
      scrub_end = on_scrub;
    }
  }
  if (scrub_end) {
    scrub_end(ScrubPhase::end, end_frac);
  }
  if (timer_to_stop != nil) {
    [timer_to_stop invalidate];
  }
  if (should_stop_loop) {
    [NSApp stop:nil];
    wake_app_runloop();
  }
}

void DesktopWindowImpl::handle_window_resign_key_main_thread() {
  MediaFlowPreviewView* target_view = nil;
  DesktopWindow::ScrubCallback scrub_end;
  double end_frac = 0.0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!dragging) {
      return;
    }
    dragging = false;
    hovering_bar = false;
    end_frac = drag_fraction;
    scrub_end = on_scrub;
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect([target_view bounds])];
  }
  if (scrub_end) {
    scrub_end(ScrubPhase::end, end_frac);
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
        // 工作空间为标准 sRGB / BT.709，显式声明 kCGColorSpaceSRGB 让 macOS WindowServer
        // 按当前显示器（Display P3 / 外接 sRGB 屏）的 ICC 正确做色域映射，避免 DeviceRGB 过饱和。
        color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (color_space == nullptr) {
          color_space = CGColorSpaceCreateDeviceRGB();
        }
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

  draw_overlay(bounds);
  draw_scrubber(bounds);
}

void DesktopWindowImpl::draw_overlay(NSRect bounds) {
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

void DesktopWindowImpl::draw_scrubber(NSRect bounds) {
  DesktopWindow::ProgressProvider provider;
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

  const CGFloat bar_w = bounds.size.width;
  const CGFloat bar_h = std::min<CGFloat>(kScrubBarHeight, bounds.size.height);
  if (bar_w <= kScrubPadX * 2.0 + 20.0 || bar_h < 28.0) {
    return;
  }

  const ProgressOverlay info = provider();
  const double frac = std::clamp(is_dragging ? current_drag_frac : info.fraction, 0.0, 1.0);

  [NSGraphicsContext saveGraphicsState];

  // 1) 深色底栏背景 + 顶部 1pt 分隔线
  [rgb_color(20, 22, 27) setFill];
  NSRectFill(NSMakeRect(0.0, 0.0, bar_w, bar_h));

  [rgb_color(56, 62, 74) setFill];
  NSRectFill(NSMakeRect(0.0, bar_h - 1.0, bar_w, 1.0));

  // 2) 顶行文字：左侧提示（拖拽时高亮 SCRUB），右侧时间与 seek 耗时
  NSFont* bar_font = [NSFont monospacedDigitSystemFontOfSize:12.0 weight:NSFontWeightMedium];
  NSString* left_hint = is_dragging ? @"SCRUB" : @"TIMELINE";
  NSDictionary<NSAttributedStringKey, id>* hint_attrs = @{
    NSFontAttributeName : bar_font,
    NSForegroundColorAttributeName :
        is_dragging ? rgb_color(255, 190, 60) : rgb_color(145, 155, 170),
  };
  const NSSize hint_size = [left_hint sizeWithAttributes:hint_attrs];
  const CGFloat text_y = std::max<CGFloat>(bar_h - hint_size.height - 4.0, 22.0);
  [left_hint drawAtPoint:NSMakePoint(kScrubPadX, text_y) withAttributes:hint_attrs];

  if (!info.label.empty()) {
    NSString* ns_label = [NSString stringWithUTF8String:info.label.c_str()];
    if (ns_label != nil) {
      NSDictionary<NSAttributedStringKey, id>* label_attrs = @{
        NSFontAttributeName : bar_font,
        NSForegroundColorAttributeName : rgb_color(224, 228, 236),
      };
      const NSSize label_size = [ns_label sizeWithAttributes:label_attrs];
      const CGFloat label_x =
          std::max<CGFloat>(kScrubPadX + 80.0, bar_w - kScrubPadX - label_size.width);
      [ns_label drawAtPoint:NSMakePoint(label_x, text_y) withAttributes:label_attrs];
    }
  }

  // 3) 轨道底槽 + 已播放进度条 + 圆形拖拽滑块
  const CGFloat track_left = kScrubPadX;
  const CGFloat track_right = bar_w - kScrubPadX;
  const CGFloat track_width = std::max<CGFloat>(1.0, track_right - track_left);
  const CGFloat thumb_cy = std::min<CGFloat>(kScrubTrackCenterY, bar_h * 0.35);
  const CGFloat track_bottom = thumb_cy - kScrubTrackHeight * 0.5;
  const CGFloat thumb_x = track_left + static_cast<CGFloat>(static_cast<double>(track_width) * frac);

  const NSRect groove_rect = NSMakeRect(track_left, track_bottom, track_width, kScrubTrackHeight);
  NSBezierPath* groove_path = [NSBezierPath bezierPathWithRoundedRect:groove_rect
                                                              xRadius:3.0
                                                              yRadius:3.0];
  [rgb_color(70, 76, 90) setFill];
  [groove_path fill];

  NSColor* accent = is_dragging ? rgb_color(255, 176, 36) : rgb_color(0, 174, 255);
  if (thumb_x > track_left) {
    const NSRect filled_rect =
        NSMakeRect(track_left, track_bottom, thumb_x - track_left, kScrubTrackHeight);
    NSBezierPath* filled_path = [NSBezierPath bezierPathWithRoundedRect:filled_rect
                                                                xRadius:3.0
                                                                yRadius:3.0];
    [accent setFill];
    [filled_path fill];
  }

  const CGFloat radius = (is_dragging || is_hovering) ? kScrubThumbActiveRadius : kScrubThumbRadius;
  const NSRect thumb_rect =
      NSMakeRect(thumb_x - radius, thumb_cy - radius, radius * 2.0, radius * 2.0);
  NSBezierPath* thumb_path = [NSBezierPath bezierPathWithOvalInRect:thumb_rect];
  [[NSColor whiteColor] setFill];
  [thumb_path fill];
  [accent setStroke];
  [thumb_path setLineWidth:2.0];
  [thumb_path stroke];

  [NSGraphicsContext restoreGraphicsState];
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

bool DesktopWindowImpl::has_scrub_callback() const noexcept {
  std::lock_guard<std::mutex> lock(mutex);
  return static_cast<bool>(on_scrub);
}

bool DesktopWindowImpl::handle_mouse_down_main_thread(NSPoint pt, NSRect bounds) {
  if (!point_in_scrub_bar(pt, bounds)) {
    return false;
  }
  DesktopWindow::ScrubCallback callback;
  MediaFlowPreviewView* target_view = nil;
  const double frac = x_to_fraction(pt.x, bounds.size.width);
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!on_scrub) {
      return false;
    }
    dragging = true;
    hovering_bar = true;
    drag_fraction = frac;
    callback = on_scrub;
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
  }
  if (callback) {
    callback(ScrubPhase::begin, frac);
  }
  return true;
}

void DesktopWindowImpl::handle_mouse_dragged_main_thread(NSPoint pt, NSRect bounds) {
  DesktopWindow::ScrubCallback callback;
  MediaFlowPreviewView* target_view = nil;
  double frac = 0.0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!dragging) {
      return;
    }
    frac = x_to_fraction(pt.x, bounds.size.width);
    drag_fraction = frac;
    hovering_bar = true;
    callback = on_scrub;
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
  }
  if (callback) {
    callback(ScrubPhase::move, frac);
  }
}

void DesktopWindowImpl::handle_mouse_up_main_thread(NSPoint pt, NSRect bounds) {
  DesktopWindow::ScrubCallback callback;
  MediaFlowPreviewView* target_view = nil;
  double frac = 0.0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!dragging) {
      return;
    }
    frac = x_to_fraction(pt.x, bounds.size.width);
    dragging = false;
    hovering_bar = point_in_scrub_bar(pt, bounds);
    drag_fraction = frac;
    callback = on_scrub;
    target_view = view;
  }
  if (target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
  }
  if (callback) {
    callback(ScrubPhase::end, frac);
  }
}

void DesktopWindowImpl::handle_mouse_moved_main_thread(NSPoint pt, NSRect bounds) {
  const bool in_bar = point_in_scrub_bar(pt, bounds);
  MediaFlowPreviewView* target_view = nil;
  bool need_redraw = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (dragging) {
      return;
    }
    if (hovering_bar != in_bar) {
      hovering_bar = in_bar;
      need_redraw = static_cast<bool>(progress_provider);
      target_view = view;
    }
  }
  if (need_redraw && target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
  }
}

void DesktopWindowImpl::handle_mouse_exited_main_thread(NSRect bounds) {
  MediaFlowPreviewView* target_view = nil;
  bool need_redraw = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (dragging || !hovering_bar) {
      return;
    }
    hovering_bar = false;
    need_redraw = static_cast<bool>(progress_provider);
    target_view = view;
  }
  if (need_redraw && target_view != nil) {
    [target_view setNeedsDisplayInRect:scrub_bar_rect(bounds)];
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
    [window setAcceptsMouseMovedEvents:YES];
    [window center];

    MediaFlowPreviewView* view = [[MediaFlowPreviewView alloc] initWithFrame:content_rect
                                                                        impl:impl_];
    [view setWantsLayer:YES];
    CAMetalLayer* metal_layer = [CAMetalLayer layer];
    metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    metal_layer.framebufferOnly = YES;
    metal_layer.displaySyncEnabled = NO;
    metal_layer.frame = [view bounds];
    metal_layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
    const CGFloat scale = [window backingScaleFactor] > 0.0 ? [window backingScaleFactor] : 1.0;
    metal_layer.contentsScale = scale;
    metal_layer.drawableSize = CGSizeMake(std::max<CGFloat>(1.0, content_rect.size.width * scale),
                                          std::max<CGFloat>(1.0, content_rect.size.height * scale));
    if (CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB)) {
      metal_layer.colorspace = srgb;
      CGColorSpaceRelease(srgb);
    }
    metal_layer.hidden = YES;
    [[view layer] addSublayer:metal_layer];

    MediaFlowOverlayView* overlay_view = [[MediaFlowOverlayView alloc] initWithFrame:content_rect
                                                                                impl:impl_];
    [overlay_view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [view addSubview:overlay_view];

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
      impl_->overlay_view = overlay_view;
      impl_->metal_layer = metal_layer;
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

void DesktopWindow::set_progress_provider(ProgressProvider provider) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->progress_provider = std::move(provider);
  }
  if ([NSThread isMainThread]) {
    impl_->request_overlay_redraw_main_thread();
  } else {
    std::weak_ptr<DesktopWindowImpl> weak = impl_;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (auto locked = weak.lock()) {
        locked->request_overlay_redraw_main_thread();
      }
    });
  }
}

void DesktopWindow::set_scrub_callback(ScrubCallback callback) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->on_scrub = std::move(callback);
  }
  if ([NSThread isMainThread]) {
    impl_->invalidate_cursor_rects_main_thread();
  } else {
    std::weak_ptr<DesktopWindowImpl> weak = impl_;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (auto locked = weak.lock()) {
        locked->invalidate_cursor_rects_main_thread();
      }
    });
  }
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

core::Status DesktopWindow::present_metal_texture(const void* mtl_texture,
                                                  const void* mtl_command_queue,
                                                  std::uint32_t rect_x, std::uint32_t rect_y,
                                                  std::uint32_t rect_w, std::uint32_t rect_h) {
  if (mtl_texture == nullptr || mtl_command_queue == nullptr || rect_w == 0 || rect_h == 0) {
    return core::ErrorCode::invalid_argument;
  }

  @autoreleasepool {
    CAMetalLayer* layer = nil;
    id<MTLRenderPipelineState> pso = nil;
    id<MTLSamplerState> sampler = nil;
    std::uint32_t vp_w = 0;
    std::uint32_t vp_h = 0;
    bool need_activate = false;

    id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)mtl_command_queue;
    id<MTLDevice> device = [queue device];
    if (device == nil) {
      return core::ErrorCode::not_ready;
    }

    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      if (!impl_->open || impl_->metal_layer == nil) {
        return core::ErrorCode::shutting_down;
      }
      layer = impl_->metal_layer;
      vp_w = std::max<std::uint32_t>(1, impl_->client_width);
      vp_h = std::max<std::uint32_t>(1, impl_->client_height);
      if (!impl_->metal_active) {
        impl_->metal_active = true;
        need_activate = true;
      }

      if (impl_->metal_present_pso == nil) {
        NSError* err = nil;
        NSString* src =
            [NSString stringWithUTF8String:mediaflow::platform::apple::kMetalPresentShaderSource];
        id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
        if (lib != nil) {
          MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
          desc.vertexFunction = [lib newFunctionWithName:@"mf_present_vs"];
          desc.fragmentFunction = [lib newFunctionWithName:@"mf_present_fs"];
          desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
          impl_->metal_present_pso = [device newRenderPipelineStateWithDescriptor:desc error:&err];
        }
        MTLSamplerDescriptor* sdesc = [[MTLSamplerDescriptor alloc] init];
        sdesc.minFilter = MTLSamplerMinMagFilterLinear;
        sdesc.magFilter = MTLSamplerMinMagFilterLinear;
        sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
        impl_->metal_present_sampler = [device newSamplerStateWithDescriptor:sdesc];
      }
      pso = impl_->metal_present_pso;
      sampler = impl_->metal_present_sampler;
    }

    if (pso == nil || sampler == nil) {
      return core::ErrorCode::render_failed;
    }

    if (layer.device != device) {
      layer.device = device;
    }
    if (need_activate) {
      std::weak_ptr<DesktopWindowImpl> weak = impl_;
      dispatch_async(dispatch_get_main_queue(), ^{
        auto locked = weak.lock();
        if (!locked) {
          return;
        }
        CAMetalLayer* ml = nil;
        MediaFlowOverlayView* ov = nil;
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (!locked->open) {
            return;
          }
          ml = locked->metal_layer;
          ov = locked->overlay_view;
        }
        if (ml != nil) {
          ml.hidden = NO;
        }
        if (ov != nil) {
          [ov setNeedsDisplay:YES];
        }
      });
    }

    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (drawable == nil) {
      return {};
    }

    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    if (cmd == nil) {
      return core::ErrorCode::render_failed;
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = drawable.texture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
    if (enc == nil) {
      return core::ErrorCode::render_failed;
    }

    const float x0 = static_cast<float>(rect_x) / static_cast<float>(vp_w);
    const float y0 = static_cast<float>(rect_y) / static_cast<float>(vp_h);
    const float x1 = static_cast<float>(rect_x + rect_w) / static_cast<float>(vp_w);
    const float y1 = static_cast<float>(rect_y + rect_h) / static_cast<float>(vp_h);
    const float rect_norm[4] = {x0, y0, x1, y1};

    id<MTLTexture> src_tex = (__bridge id<MTLTexture>)mtl_texture;
    [enc setRenderPipelineState:pso];
    [enc setVertexBytes:rect_norm length:sizeof(rect_norm) atIndex:0];
    [enc setFragmentTexture:src_tex atIndex:0];
    [enc setFragmentSamplerState:sampler atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];

    [cmd presentDrawable:drawable];
    [cmd commit];
    return {};
  }
}

}  // namespace mediaflow::platform::macos
