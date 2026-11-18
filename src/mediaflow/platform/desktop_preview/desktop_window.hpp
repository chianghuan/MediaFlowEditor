#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/frame_output.hpp"

namespace mediaflow::platform::desktop_preview {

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

  core::Status present(const core::Token& token, const core::FrameRef& frame) override;
  Snapshot snapshot() const;

 private:
  DesktopWindow& window_;
};

}  // namespace mediaflow::platform::desktop_preview
