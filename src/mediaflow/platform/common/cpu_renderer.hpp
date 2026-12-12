// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <vector>

#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::common {

class DesktopGpuContext final : public hal::IGpuContext {
 public:
  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override;
  core::Expected<hal::ImportedTexture> import_texture(
      const hal::ExternalTexture& external) override;

  // 释放全部纹理池。池内空闲纹理持有上游置入的 FrameRef owner，其所属池
  // 通常位于 Flow 内的阶段中；必须在 Flow 析构之前调用，否则 owner 归还时
  // 会访问已销毁的池。调用后仍可继续 import/render（会按需重建池）。
  void clear_texture_pools() noexcept {
    pools_.clear();
    imported_pool_.reset();
  }

 private:
  struct Entry {
    hal::TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  core::InlineExecutor base_;
  core::SerialExecutor strand_{base_};
  std::vector<Entry> pools_;
  // 零拷贝导入专用轻量壳池：不分配未使用的 pixels 缓冲，仅包装外部 native_handle 与 owner。
  std::unique_ptr<core::FrameBufferPool> imported_pool_;
};

class DesktopCpuRenderer final : public hal::IRenderer, public hal::ICompositorRenderer {
 public:
  DesktopCpuRenderer() = default;

  // ---- hal::ICompositorRenderer ----------------------------------------
  hal::RendererCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::RendererConfig& config) override;
  core::Task<core::Expected<hal::RenderResult>> render(
      const hal::RenderRequest& request, const core::VideoToken& token) override;
  std::chrono::nanoseconds latency() const noexcept override { return latency_; }

  // ---- hal::IRenderer --------------------------------------------------
  hal::IGpuContext& context() noexcept override { return context_; }
  hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }
  // CPU 后端不做 GPU 色彩转换，color_convert_renderer() 保持默认返回 nullptr。

  // 主人侧拆除钩子：必须在引用本渲染器的 Flow 析构之前调用。
  void release_resources() noexcept { context_.clear_texture_pools(); }

 private:
  DesktopGpuContext context_;
  hal::RendererConfig config_;
  bool configured_ = false;
  std::chrono::nanoseconds latency_{0};
};

}  // namespace mediaflow::platform::common
