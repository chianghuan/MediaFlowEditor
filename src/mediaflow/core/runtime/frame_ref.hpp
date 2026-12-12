// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 数据面帧句柄：对池化缓冲的引用计数引用。
//
// 设计对应 runtime-frame-graph design D1/D2/D15：
//  - token 保持小对象；帧载荷经通用缓冲句柄（BufferHandle）承接真实纹理 /
//    CVPixelBuffer / AHardwareBuffer，Stage 与 Flow 不直接依赖任何平台像素缓冲类型。
//  - 帧一旦发布即不可变：FrameRef 只暴露 const 访问；填充由生产者经
//    FrameBufferPool::acquire() 拿到可变句柄完成，之后构造 FrameRef 下发。
//  - 引用计数为原子；最后一个引用释放时缓冲归还所属帧池，归还可在任意线程发生。
//    GPU 异步后端必须在提交时额外持有一份引用直到完成信号到达（FrameSync），
//    否则缓冲会在 GPU 仍在读写时被池复用。

#include <cstddef>
#include <cstdint>

#include "mediaflow/core/runtime/buffer_pool.hpp"

namespace mediaflow::core {

// GPU 就绪序号：0 表示载荷已可用（CPU 路径或已完成同步）；非 0 表示该帧的上游 GPU
// 工作尚未完成，读取像素前必须等待后端 timeline 到达该值（IGpuContext::wait_cpu）。
// 序号随 FrameRef 拷贝传播，使依赖关系可以跨节点以零额外元数据流转。
struct FrameSync {
  std::uint64_t seq = 0;

  bool ready() const noexcept { return seq == 0; }
  friend bool operator==(const FrameSync&, const FrameSync&) noexcept = default;
};

class FrameRef {
 public:
  FrameRef() noexcept = default;

  // 生产者路径：handle 在填充完毕后移交给 FrameRef 发布；
  // GPU 异步后端传入本次提交的序号，CPU 后端保持默认 0（立即就绪）。
  explicit FrameRef(BufferHandle handle, FrameSync sync = {}) noexcept
      : handle_(std::move(handle)), sync_(sync) {}

  FrameRef(const FrameRef&) noexcept = default;
  FrameRef& operator=(const FrameRef&) noexcept = default;
  FrameRef(FrameRef&&) noexcept = default;
  FrameRef& operator=(FrameRef&&) noexcept = default;
  ~FrameRef() noexcept = default;

  bool valid() const noexcept { return handle_.valid(); }
  explicit operator bool() const noexcept { return valid(); }

  // 只读视图；返回 nullptr 表示无效帧。
  const void* payload() const noexcept { return handle_.data(); }
  std::size_t size() const noexcept { return handle_.size(); }

  // 类型化只读访问；T 必须与创建该缓冲的 traits 约定一致。
  template <class T>
  const T* as() const noexcept {
    return static_cast<const T*>(payload());
  }

  // 底层缓冲句柄（可传给渲染/编码后端做零拷贝转发）。
  const BufferHandle& handle() const noexcept { return handle_; }

  // GPU 就绪序号；默认 0 = 已就绪。
  FrameSync sync() const noexcept { return sync_; }
  void set_sync(FrameSync sync) noexcept { sync_ = sync; }

  void reset() noexcept {
    handle_.reset();
    sync_ = {};
  }

 private:
  BufferHandle handle_;
  FrameSync sync_;
};

}  // namespace mediaflow::core
