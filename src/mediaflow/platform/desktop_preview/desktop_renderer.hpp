#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <vector>

#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::desktop_preview {

class DesktopGpuContext final : public hal::IGpuContext {
 public:
  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override;
  core::Expected<hal::ImportedTexture> import_texture(
      const hal::ExternalTexture& external) override;

 private:
  struct Entry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  core::InlineExecutor base_;
  core::SerialExecutor strand_{base_};
  std::vector<Entry> pools_;
};

class DesktopCpuRenderer final : public hal::IRenderer {
 public:
  DesktopCpuRenderer() = default;

  hal::RendererCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::RendererConfig& config) override;
  core::Task<core::Expected<hal::RenderResult>> render(
      const hal::RenderRequest& request, const core::Token& token) override;
  std::chrono::nanoseconds latency() const noexcept override { return latency_; }
  hal::IGpuContext& context() noexcept override { return context_; }

 private:
  DesktopGpuContext context_;
  hal::RendererConfig config_;
  bool configured_ = false;
  std::chrono::nanoseconds latency_{0};
};

}  // namespace mediaflow::platform::desktop_preview
