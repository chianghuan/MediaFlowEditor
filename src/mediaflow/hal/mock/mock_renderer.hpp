// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 渲染器与可观测诊断（合成阶段测试用）。
//
// 只记录请求元信息并产出占位纹理：图层顺序、变换、透明度、混合模式与 pts
// 都能被测试断言；像素合成本身由平台后端负责。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::hal {

struct MockRenderCall {
  std::vector<RenderLayer> layers;  // 按提交顺序保存（FrameRef 拷贝保持载荷存活）
  std::chrono::nanoseconds pts{0};
  std::uint64_t epoch = 0;
  std::chrono::nanoseconds render_latency{0};
};

class MockGpuContext final : public IGpuContext {
 public:
  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const TextureDescriptor& descriptor) override;
  core::Expected<ImportedTexture> import_texture(const ExternalTexture& external) override;

 private:
  struct Entry {
    TextureDescriptor descriptor;
    std::unique_ptr<core::FrameBufferPool> pool;
  };

  // 声明顺序保证 strand_ 依赖的 base_ 先构造、后销毁。
  core::InlineExecutor base_;
  core::SerialExecutor strand_{base_};
  std::vector<Entry> pools_;
};

class MockRenderer final : public IRenderer, public ICompositorRenderer {
 public:
  explicit MockRenderer(std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(2));

  // ---- hal::ICompositorRenderer ----------------------------------------
  RendererCapabilities query_capabilities() const noexcept override;
  core::Status configure(const RendererConfig& config) override;
  core::Task<core::Expected<RenderResult>> render(const RenderRequest& request,
                                                  const core::VideoToken& token) override;
  std::chrono::nanoseconds latency() const noexcept override;

  // ---- hal::IRenderer --------------------------------------------------
  IGpuContext& context() noexcept override;
  ICompositorRenderer* compositor_renderer() noexcept override { return this; }

  bool configured() const noexcept { return configured_; }
  std::size_t render_count() const noexcept { return calls_.size(); }
  const std::vector<MockRenderCall>& calls() const noexcept { return calls_; }
  // 无调用时返回 nullptr，避免测试误用空容器。
  const MockRenderCall* last_call() const noexcept {
    return calls_.empty() ? nullptr : &calls_.back();
  }

  // 下一次 render 返回指定错误码（一次性）。
  void fail_next(core::ErrorCode error) noexcept { pending_failure_ = error; }

 private:
  std::chrono::nanoseconds fixed_latency_;
  bool configured_ = false;
  RendererConfig config_;
  MockGpuContext context_;
  std::vector<MockRenderCall> calls_;
  core::ErrorCode pending_failure_ = core::ErrorCode::none;
};

// 诊断入口：非 mock 渲染器返回 nullptr。
MockRenderer* mock_renderer(IRenderer& renderer) noexcept;

}  // namespace mediaflow::hal
