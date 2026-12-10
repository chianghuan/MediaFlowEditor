// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/frame_output.hpp"

namespace mediaflow::platform::windows {

struct DesktopWindowConfig {
  std::uint32_t width = 640;
  std::uint32_t height = 360;
  std::wstring title;
};

class DesktopPresenter;

class DesktopWindow {
 public:
  explicit DesktopWindow(DesktopWindowConfig config);
  ~DesktopWindow();

  DesktopWindow(const DesktopWindow&) = delete;
  DesktopWindow& operator=(const DesktopWindow&) = delete;

  core::Status create();
  int run_message_loop();
  void close() noexcept;
  bool is_open() const noexcept;
  std::pair<std::uint32_t, std::uint32_t> client_size() const noexcept;

  // 键盘按下回调（虚拟键码，见 VK_*）。在消息循环线程触发。
  using KeyCallback = std::function<void(std::uint32_t virtual_key)>;
  void set_key_callback(KeyCallback callback);

  // 左上角文本叠层（如毫秒读秒器）。在消息线程的 WM_PAINT 中同步调用，
  // 返回的文本为空时不绘制。
  using OverlayProvider = std::function<std::wstring()>;
  void set_overlay_provider(OverlayProvider provider);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  friend class DesktopPresenter;
};

class DesktopPresenter final : public core::IFramePresenter {
 public:
  struct Snapshot {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t sequence = 0;
    std::vector<std::uint8_t> bgra;
  };

  explicit DesktopPresenter(DesktopWindow& window) : window_(window) {}

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override;
  // 直接提交视口尺寸的 BGRA 缓冲（输出面缩放后使用），不改变窗口尺寸语义。
  core::Status present_bgra(const std::uint8_t* pixels, std::uint32_t width,
                            std::uint32_t height);
  Snapshot snapshot() const;

 private:
  core::Status submit_pixels(const std::uint8_t* source, std::uint32_t width,
                             std::uint32_t height, bool swap_red_blue);

  DesktopWindow& window_;
};

}  // namespace mediaflow::platform::windows
