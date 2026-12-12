// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Apple Metal GPU 上下文（macOS / iOS 共享）：
// - 持有全局共享 MTLDevice、会话独立 MTLCommandQueue 与 CVMetalTextureCache；
// - 拥有独立专属 1 线程 GPU 编码/提交执行器（与通用 CPU pool 物理隔离）；
// - 按 (TextureKind, PixelFormat, width, height) 池化管理 MTLTexture 与 UMA 共享缓冲。
//
// 本头文件不含任何 Objective-C / Metal SDK 头文件，可被纯 C++ 编译单元包含。

#include <cstdint>
#include <memory>

#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::platform::apple {

class MetalGpuContext final : public hal::IGpuContext {
 public:
  MetalGpuContext();
  ~MetalGpuContext() override;

  MetalGpuContext(const MetalGpuContext&) = delete;
  MetalGpuContext& operator=(const MetalGpuContext&) = delete;

  // 当前机器是否具备可用 Metal 设备。
  bool valid() const noexcept;

  core::SerialExecutor& executor() noexcept override;
  core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override;
  core::Expected<hal::ImportedTexture> import_texture(
      const hal::ExternalTexture& external) override;

  // 停播排空后调用：释放池中持有的 MTLTexture 与上游 FrameRef owner，避免析构顺序 UAF。
  void clear_pools() noexcept;

  // GPU 侧 timeline：MTLSharedEvent 的 signaledValue 天然是 timeline 值，
  // 提交时 encodeSignalEvent 推进，CPU 侧 waitUntilSignaledValue 等待同一数值。
  // 设备不支持共享事件时返回 false，各提交退回"提交后阻塞等待"的同步语义。
  bool timeline_available() const noexcept;
  std::uint64_t next_timeline_value() noexcept;
  bool wait_cpu(core::FrameSync sync) override;

  // 供同层 MetalRenderer 与 macOS CAMetalLayer 呈现器读取底层 Metal 对象（不透明指针）。
  void* native_device() const noexcept;
  void* native_command_queue() const noexcept;
  // id<MTLSharedEvent>；仅 timeline_available() 为真时非空。
  void* native_shared_event() const noexcept;

  // 从 FrameRef（载荷为 MetalTextureStorage）提取第 plane_index 个 id<MTLTexture>（无所有权）。
  static const void* plane_texture(const core::FrameRef& frame,
                                   std::size_t plane_index = 0) noexcept;
  static std::size_t plane_count(const core::FrameRef& frame) noexcept;

  // 将 UMA 共享目标纹理回读到该帧的 cpu_pixels 缓冲（仅 cpu_buffer 形态有效）。
  static bool readback_to_cpu(const core::FrameRef& frame) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::apple
